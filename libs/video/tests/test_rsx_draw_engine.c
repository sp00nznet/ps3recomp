/*
 * ps3recomp - the platform-neutral halves of the RSX draw engine
 *
 * Everything here runs with no GPU and no host graphics API: the engine is
 * driven through rsx_draw_engine_method(), exactly as the FIFO walker drives
 * it, against a stub backend that records what it was asked for. That is the
 * only way to check the four pieces whose bugs are silent -- a surface that is
 * reallocated when it should not be, a texture unit that samples guest memory
 * instead of the render target at the same address, a texture that never
 * updates because its content hash is only taken once, and a pipeline that is
 * recompiled every time a constant changes.
 *
 * Builds and runs on Linux as well as macOS; nothing in it is Apple-specific.
 */
#include "rsx_draw_engine.h"
#include "rsx_primitives.h"   /* RSX_PRIMITIVE_* */
#include "rsx_test_programs.h"
#include "rsx_tiling.c"        /* the engine looks the bound tiles up there */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>            /* dup/dup2: capture the churn report */

static int g_failures;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        if (cond) {                                                           \
            printf("[PASS] " __VA_ARGS__); printf("\n");                      \
        } else {                                                              \
            printf("[FAIL] " __VA_ARGS__);                                    \
            printf("   (%s:%d)\n", __FILE__, __LINE__);                       \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

/* ---- the guest memory the engine reads ---------------------------------- */
/*
 * Two number spaces, as on the hardware: an RSX offset means one thing in the
 * IO-mapped main-memory context and another in local video memory. The test's
 * map puts main at the bottom of the buffer and local above it, which is what
 * lets the surface-keying check bind two different objects at one offset.
 */
#define GUEST_BYTES     (16u << 20)
#define GUEST_LOCAL_EA  (8u << 20)

u8* vm_base;
u32 ppu_vm_size;

u32 cellGcmResolveLocated(int local, u32 offset)
{
    return local ? GUEST_LOCAL_EA + offset : offset;
}

u32 cellGcmResolveIO(u32 offset)
{
    return offset < GUEST_LOCAL_EA ? offset : 0;
}

/* No cellGcmSys here: nothing was registered before the engine came up. */
void cellGcm_replay_display_buffers_to_engine(void) {}

/* ---- the stub backend ---------------------------------------------------- */

#define STUB_MAX_OBJECTS 8192
/* Colour clears kept by surface, so a test can say which targets were hit. */
#define STUB_MAX_CLEARED 8

typedef struct {
    u32 next_handle;
    u8  alive[STUB_MAX_OBJECTS];
    u8  n_released[STUB_MAX_OBJECTS];   /* release calls per handle: each object is released once */

    int n_texture_create, n_texture_release, n_texture_upload;
    int n_color_create, n_color_release, n_color_seeded;
    int n_depth_create, n_depth_snapshot;
    u32 snapshot_w, snapshot_h;        /* the last depth snapshot request */
    int n_pipeline_create;
    rsx_be_render_state pipeline_rs;   /* the last pipeline's render state */
    int n_draw, n_clear_color, n_clear_ds, n_present;
    u32 cleared[STUB_MAX_CLEARED];

    /* the last draw's bindings */
    u32 bound_tex[RSX_BE_MAX_TEXTURES];
    u32 bound_mask;
    u32 bound_rt[RSX_BE_MAX_COLOR_TARGETS];
    u32 bound_rt_count;
    u32 pipeline_rt_count;
    u32 bound_surface, bound_depth, bound_pipeline;
    u32 draw_vertices, draw_indices, draw_stride;
    float captured_vertices[16][64];
    u32 captured_indices[24];
    float draw_first_vertex[4];   /* ATTR0 of the first vertex handed over */
    rsx_topology draw_topology;
    u32 scissor[4];
    u32 stencil_ref;
    float depth_bounds[2];
    int n_depth_bounds;
    u32 last_created_texture, last_created_color;
    u32 last_released;
    float last_clear_depth;
    int n_depth_readback;
    u32 color_w, color_h;         /* size of the last colour surface created */
    float vp_xf[8];               /* viewport epilogue after the VS constants */
    rsx_be_sampler_desc last_samplers[RSX_BE_MAX_TEXTURES];
    char last_ps[4096];           /* pixel shader source of the last pipeline */
    rsx_be_format last_texture_format;
} StubState;

static StubState stub;

static u32 stub_handle(void)
{
    if (stub.next_handle + 1 >= STUB_MAX_OBJECTS) return 0;
    const u32 h = ++stub.next_handle;
    stub.alive[h] = 1;
    return h;
}

static int stub_init(void* u, u32 w, u32 h) { (void)u; (void)w; (void)h; return 0; }
static void stub_shutdown(void* u) { (void)u; }
static void stub_submit(void* u, u32 reason) { (void)u; (void)reason; }

static u32 stub_texture_create(void* u, rsx_be_format f, u32 w, u32 h, u32 mips,
                               u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)u; (void)w; (void)h; (void)mips; (void)faces;
    (void)remap; (void)rsx_fmt;
    stub.n_texture_create++;
    stub.last_texture_format = f;
    stub.last_created_texture = stub_handle();
    return stub.last_created_texture;
}

/* The first 16 bytes of the last upload: four R,G,B,A texels. */
static u8 g_upload_first[16];

static void stub_texture_upload(void* u, u32 t, u32 face, u32 mip, u32 w, u32 h,
                                const void* src, u32 row, u32 rows)
{
    (void)u; (void)t; (void)face; (void)mip; (void)w; (void)h;
    (void)row; (void)rows;
    if (src) memcpy(g_upload_first, src, sizeof g_upload_first);
    stub.n_texture_upload++;
}

static void stub_release(void* u, u32 handle)
{
    (void)u;
    if (handle && handle < STUB_MAX_OBJECTS) { stub.alive[handle] = 0; stub.n_released[handle]++; }
    stub.last_released = handle;
}

static void stub_texture_release(void* u, u32 handle)
{ stub.n_texture_release++; stub_release(u, handle); }

static u32 stub_color_create(void* u, rsx_be_format f, u32 w, u32 h,
                             const void* seed, u32 seed_row)
{
    (void)u; (void)f; (void)seed_row;
    stub.n_color_create++;
    stub.color_w = w; stub.color_h = h;
    if (seed) stub.n_color_seeded++;
    stub.last_created_color = stub_handle();
    return stub.last_created_color;
}

static void stub_color_release(void* u, u32 handle)
{ stub.n_color_release++; stub_release(u, handle); }

static u32 stub_surface_view(void* u, u32 surface, u32 remap, u32 fmt)
{ (void)u; (void)remap; (void)fmt; return surface; }

static u32 stub_depth_create(void* u, u32 w, u32 h)
{ (void)u; (void)w; (void)h; stub.n_depth_create++; return stub_handle(); }

/* Set by a test: the backend keeps one snapshot texture per depth target and
 * hands the same handle back, refilled, while it is alive (as the Vulkan
 * backend does). Otherwise every request returns a new texture. */
static int g_snapshot_in_place;
static u32 g_snapshot_kept;
static u32 stub_depth_snapshot(void* u, u32 d, u32 w, u32 h)
{
    (void)u; (void)d; stub.snapshot_w = w; stub.snapshot_h = h; stub.n_depth_snapshot++;
    if (g_snapshot_in_place && g_snapshot_kept && stub.alive[g_snapshot_kept]) return g_snapshot_kept;
    g_snapshot_kept = stub_handle();
    return g_snapshot_kept;
}

static u32 stub_pipeline_create(void* u, const char* vs, const char* ps,
                                const rsx_be_render_state* rs,
                                const rsx_vertex_layout_plan* layout,
                                u32 stride, rsx_be_format rt, u32 rt_count)
{
    (void)u; (void)rs; (void)layout; (void)stride; (void)rt;
    if (!vs || !ps || !*vs || !*ps) return 0;
    stub.n_pipeline_create++;
    stub.pipeline_rt_count = rt_count;
    stub.pipeline_rs = *rs;
    snprintf(stub.last_ps, sizeof stub.last_ps, "%s", ps);
    return stub_handle();
}

static void stub_pipeline_release(void* u, u32 p) { (void)u; (void)p; }

static void stub_bind_targets(void* u, const u32* s, u32 count, u32 d)
{
    (void)u;
    stub.bound_surface = count ? s[0] : 0;
    stub.bound_rt_count = count;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        stub.bound_rt[i] = (i < count) ? s[i] : 0;
    stub.bound_depth = d;
}
static void stub_bind_pipeline(void* u, u32 p) { (void)u; stub.bound_pipeline = p; }
static void stub_bind_vs(void* u, const void* d, u32 n)
{
    (void)u;
    if (d && n >= RSX_DSP_NUM_CONSTANTS * 16u + sizeof stub.vp_xf)
        memcpy(stub.vp_xf, (const u8*)d + RSX_DSP_NUM_CONSTANTS * 16u, sizeof stub.vp_xf);
}
static void stub_bind_ps(void* u, const void* d, u32 n) { (void)u; (void)d; (void)n; }

static void stub_bind_textures(void* u, const u32* tex,
                               const rsx_be_sampler_desc* smp, u32 mask)
{
    (void)u;
    memcpy(stub.bound_tex, tex, sizeof stub.bound_tex);
    if (smp) memcpy(stub.last_samplers, smp, sizeof stub.last_samplers);
    stub.bound_mask = mask;
}

static void stub_bind_vtextures(void* u, const u32* tex,
                                const rsx_be_sampler_desc* smp, u32 mask)
{ (void)u; (void)tex; (void)smp; (void)mask; }

static void stub_viewport(void* u, float x, float y, float w, float h)
{ (void)u; (void)x; (void)y; (void)w; (void)h; }

static void stub_scissor(void* u, u32 x, u32 y, u32 w, u32 h)
{
    (void)u;
    stub.scissor[0] = x; stub.scissor[1] = y;
    stub.scissor[2] = w; stub.scissor[3] = h;
}

static void stub_stencil_ref(void* u, u32 r) { (void)u; stub.stencil_ref = r; }
static void stub_depth_bounds(void* u, float lo, float hi)
{
    (void)u;
    stub.depth_bounds[0] = lo; stub.depth_bounds[1] = hi;
    stub.n_depth_bounds++;
}

static void stub_draw(void* u, rsx_topology topology, const void* verts,
                      u32 count, u32 stride, const u32* indices,
                      u32 index_count)
{
    (void)u; (void)indices;
    stub.n_draw++;
    memset(stub.draw_first_vertex, 0, sizeof stub.draw_first_vertex);
    if (verts && stride >= sizeof stub.draw_first_vertex)
        memcpy(stub.draw_first_vertex, verts, sizeof stub.draw_first_vertex);
    memset(stub.captured_vertices, 0, sizeof stub.captured_vertices);
    memset(stub.captured_indices, 0, sizeof stub.captured_indices);
    if (verts && stride <= sizeof stub.captured_vertices[0])
        for (u32 i = 0; i < count && i < 16; i++)
            memcpy(stub.captured_vertices[i], (const u8*)verts + i * stride, stride);
    if (indices)
        memcpy(stub.captured_indices, indices,
               (index_count < 24 ? index_count : 24) * sizeof(u32));
    stub.draw_topology = topology;
    stub.draw_vertices = count;
    stub.draw_stride = stride;
    stub.draw_indices = index_count;
}

static void stub_clear_color(void* u, u32 s, const float rgba[4])
{
    (void)u; (void)rgba;
    if (stub.n_clear_color < (int)STUB_MAX_CLEARED)
        stub.cleared[stub.n_clear_color] = s;
    stub.n_clear_color++;
}

static void stub_clear_ds(void* u, u32 d, u32 f, float z, u8 s)
{ (void)u; (void)d; (void)f; (void)s; stub.n_clear_ds++; stub.last_clear_depth = z; }

static u32 presented_surface;
static void stub_present(void* u, u32 s) { (void)u; presented_surface = s; stub.n_present++; }

/* One pixel of a surface, in the R,G,B,A order rsx_texture_decode produces:
 * the readback hook has to put those back into the guest's A8R8G8B8. */
static u8 g_stub_pixel[4] = { 0x11, 0x22, 0x33, 0x44 };
/* An FP16 surface's pixel: R,G,B,A halves 1.0, 2.0, 3.0, 4.0, little-endian
 * as a host GPU hands them back. */
static const u8 g_stub_pixel16[8] = { 0x00, 0x3C, 0x00, 0x40, 0x00, 0x42, 0x00, 0x44 };

/* With g_stub_ramp set, pixel (c, r) reads back as R,G,B,A = 4c+1, 4c+2,
 * 4c+3, 0x80+r instead, so every byte of a row is distinct. */
static int g_stub_ramp;

/* The engine asks for rows packed at the surface's own pixel size, so the
 * pitch tells the two formats apart. */
static void stub_readback(void* u, u32 s, u32 x, u32 y, u32 w, u32 h,
                          void* out, u32 pitch)
{
    (void)u; (void)s; (void)x; (void)y;
    const u32 bpp = pitch >= w * 8u ? 8u : 4u;
    for (u32 r = 0; r < h; r++)
        for (u32 c = 0; c < w; c++) {
            u8* p = (u8*)out + (size_t)r * pitch + c * bpp;
            if (bpp == 8u) { memcpy(p, g_stub_pixel16, 8); continue; }
            if (!g_stub_ramp) { memcpy(p, g_stub_pixel, 4); continue; }
            p[0] = (u8)(4u * c + 1u); p[1] = (u8)(4u * c + 2u); p[2] = (u8)(4u * c + 3u);
            p[3] = (u8)(0x80u + r);
        }
}

/* Every depth target reads back as g_readback_depth, 0.5 unless a test sets
 * it, which Z24S8 stores as 0x800000. */
static float g_readback_depth = 0.5f;
static int stub_depth_readback(void* u, u32 d, u32 x, u32 y, u32 w, u32 h,
                               float* out, u32 pitch)
{
    (void)u; (void)d; (void)x; (void)y;
    stub.n_depth_readback++;
    for (u32 r = 0; r < h; r++)
        for (u32 c = 0; c < w; c++)
            *(float*)((u8*)out + (size_t)r * pitch + c * 4u) = g_readback_depth;
    return 0;
}

/* The last rectangle pushed into a colour target, its first pixel and the
 * first 64 bytes of its first row. */
static struct { int n; u32 surface, x, y, w, h; u8 first[4]; u8 row[64]; } g_written;

static void stub_color_write(void* u, u32 s, u32 x, u32 y, u32 w, u32 h,
                             const void* rows, u32 row_bytes)
{
    (void)u; (void)row_bytes;
    g_written.n++;
    g_written.surface = s; g_written.x = x; g_written.y = y;
    g_written.w = w; g_written.h = h;
    memcpy(g_written.first, rows, 4);
    memcpy(g_written.row, rows, w * 4u < sizeof g_written.row ? w * 4u : sizeof g_written.row);
}

static const rsx_draw_backend g_stub_backend = {
    .user = NULL,
    .init = stub_init,
    .shutdown = stub_shutdown,
    .submit_and_wait = stub_submit,
    .texture_create = stub_texture_create,
    .texture_upload = stub_texture_upload,
    .texture_release = stub_texture_release,
    .color_target_create = stub_color_create,
    .color_target_release = stub_color_release,
    .color_target_write = stub_color_write,
    .surface_view = stub_surface_view,
    .depth_target_create = stub_depth_create,
    .depth_target_release = stub_release,
    .depth_snapshot = stub_depth_snapshot,
    .pipeline_create = stub_pipeline_create,
    .pipeline_release = stub_pipeline_release,
    .bind_targets = stub_bind_targets,
    .bind_pipeline = stub_bind_pipeline,
    .bind_vs_constants = stub_bind_vs,
    .bind_ps_constants = stub_bind_ps,
    .bind_textures = stub_bind_textures,
    .bind_vertex_textures = stub_bind_vtextures,
    .set_viewport = stub_viewport,
    .set_scissor = stub_scissor,
    .set_stencil_ref = stub_stencil_ref,
    .set_depth_bounds = stub_depth_bounds,
    .draw = stub_draw,
    .clear_color = stub_clear_color,
    .clear_depth_stencil = stub_clear_ds,
    .present = stub_present,
    .readback = stub_readback,
    .depth_readback = stub_depth_readback,
};

/* ---- driving the engine -------------------------------------------------- */

#define M_CONTEXT_DMA_COLOR_B 0x018C
#define M_CONTEXT_DMA_COLOR_A 0x0194
#define M_CONTEXT_DMA_COLOR_C 0x01B4
#define M_CONTEXT_DMA_COLOR_D 0x01B8
#define M_SURFACE_CLIP_H      0x0200
#define M_SURFACE_CLIP_V      0x0204
#define M_SURFACE_FORMAT      0x0208
#define M_COLOR_A_PITCH       0x020C
#define M_COLOR_A_OFFSET      0x0210
#define M_ZETA_OFFSET         0x0214
#define M_COLOR_B_OFFSET      0x0218
#define M_COLOR_TARGET        0x0220
#define M_CONTEXT_DMA_ZETA    0x0198
#define M_ZSTENCIL_CLEAR      0x1D8C
#define M_ZETA_PITCH          0x022C
#define M_COLOR_MASK          0x0324
#define M_DEPTH_WRITE         0x0A70
#define M_DEPTH_TEST          0x0A74
#define M_COLOR_C_OFFSET      0x0288
#define M_COLOR_D_OFFSET      0x028C
#define M_ALPHA_TEST_ENABLE   0x0304
#define M_ALPHA_FUNC          0x0308
#define M_ALPHA_REF           0x030C
#define M_SCISSOR_H           0x08C0
#define M_SCISSOR_V           0x08C4
#define M_VTXBUF_OFFSET       0x1680
#define M_VTXFMT              0x1740
#define M_BEGIN_END           0x1808
#define M_DRAW_ARRAYS         0x1814
#define M_INLINE_ARRAY        0x1818
#define M_TEX_UNIT            0x1A00   /* + unit * 0x20 */
#define M_ALPHA_TEST_ENABLE   0x0304
#define M_ALPHA_FUNC          0x0308
#define M_STENCIL_FUNC_REF    0x0334
#define M_DEPTH_BOUNDS_ENABLE 0x0380
#define M_FP_OFFSET           0x08E4
#define M_DEPTH_BOUNDS_MIN    0x0384
#define M_DEPTH_BOUNDS_MAX    0x0388
#define M_CLEAR_BUFFERS       0x1D94
#define M_VP_UPLOAD_CONST_ID  0x1EFC
#define M_VP_UPLOAD_CONST     0x1F00

#define DMA_LOCAL  0xFEED0000u
#define DMA_MAIN   0xFEED0001u

#define VTX_OFFSET  0x00010000u        /* main memory, well clear of ea 0 */
#define TEX_OFFSET  0x00020000u

static void m(u32 method, u32 arg) { rsx_draw_engine_method(method, arg); }

static void engine_up_with(const rsx_draw_backend* be)
{
    memset(&stub, 0, sizeof stub);
    rsx_draw_engine_set_backend(be);
    if (rsx_draw_engine_init(1280, 720) != 0) {
        printf("[FAIL] engine init\n");
        exit(1);
    }
    /* One 256x256 surface in local memory, and a vertex array in main. */
    m(M_CONTEXT_DMA_COLOR_A, DMA_LOCAL);
    m(M_SURFACE_CLIP_H, 256u << 16);
    m(M_SURFACE_CLIP_V, 256u << 16);
    m(M_COLOR_A_OFFSET, 0x40000u);
    /* type 2 (float32), size 4, stride 16; bit 31 of the offset = main. */
    m(M_VTXFMT, 2u | (4u << 4) | (16u << 8));
    m(M_VTXBUF_OFFSET, 0x80000000u | VTX_OFFSET);
}

static void engine_up(void) { engine_up_with(&g_stub_backend); }

static void engine_down(void)
{
    rsx_draw_engine_shutdown();
    rsx_draw_engine_set_backend(NULL);
}

static void draw_triangle(void)
{
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    m(M_DRAW_ARRAYS, 0u | ((3u - 1u) << 24));
    m(M_BEGIN_END, 0u);
}

/* Bind unit 0 at `offset` in `location` (0 = local, 1 = main), 4x4 A8R8G8B8
 * linear with one level. */
static void bind_texture_unit(u32 location, u32 offset)
{
    const u32 dma = (location == RSX_LOCATION_MAIN) ? 2u : 1u;
    m(M_TEX_UNIT + 0x00, offset);
    m(M_TEX_UNIT + 0x04, dma | (2u << 4) | ((0x85u | 0x20u) << 8) | (1u << 16));
    m(M_TEX_UNIT + 0x0C, 0x80000000u);        /* control0: unit enable */
    m(M_TEX_UNIT + 0x10, 0xAAE4u);            /* identity crossbar */
    m(M_TEX_UNIT + 0x18, (4u << 16) | 4u);    /* image rect 4x4 */
}

/* ---- 1. the surface set -------------------------------------------------- */

static void test_surface_set(void)
{
    printf("-- surface set\n");
    engine_up();

    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 1 && stub.n_clear_color == 1,
          "a clear registers the bound colour surface (%d create, %d clear)",
          stub.n_color_create, stub.n_clear_color);
    const u32 first = stub.last_created_color;

    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 1,
          "the same (context, offset, size, format) is the same surface");

    /* A size change reallocates and retires the old target. */
    m(M_SURFACE_CLIP_H, 512u << 16);
    m(M_SURFACE_CLIP_V, 512u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 2 && stub.n_color_release == 1 &&
          stub.alive[first] == 0,
          "a size change reallocates and releases the old target");

    /* An offset change is a different surface, and does not disturb the
     * first. */
    m(M_COLOR_A_OFFSET, 0x80000u);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 3 && stub.n_color_release == 1,
          "a different offset is a different surface");

    /* The same offset in the OTHER context DMA is also a different surface:
     * RSX offsets are two overlapping number spaces. */
    m(M_CONTEXT_DMA_COLOR_A, DMA_MAIN);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 4 && stub.n_color_release == 1,
          "the same offset in another context DMA is another surface");

    /* Main memory that the IO table maps is seeded from the guest's own
     * bytes; local memory is not, because nothing guarantees it is backed. */
    CHECK(stub.n_color_seeded == 1,
          "only the main-memory surface was seeded from guest bytes (%d)",
          stub.n_color_seeded);

    /* An implausible clip does not destroy a live target. */
    const int creates = stub.n_color_create;
    m(M_SURFACE_CLIP_H, 60000u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == creates,
          "an implausible surface declaration keeps the existing target");

    engine_down();
}

/* ---- 2. surface aliasing on texture bind --------------------------------- */

static void test_surface_aliasing(void)
{
    printf("-- surface aliasing\n");
    engine_up();

    /* Render into a surface in MAIN memory, then sample a texture unit bound
     * at the same offset in the same context: the unit must read the live
     * target, not the guest bytes behind it. That is what every reflection,
     * shadow composite and post-process pass depends on. */
    m(M_CONTEXT_DMA_COLOR_A, DMA_MAIN);
    m(M_COLOR_A_OFFSET, TEX_OFFSET);
    m(M_CLEAR_BUFFERS, 0xF0u);
    const u32 surface = stub.last_created_color;

    /* Now draw into a DIFFERENT surface while sampling that one. */
    m(M_COLOR_A_OFFSET, 0x90000u);
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET);
    draw_triangle();
    CHECK(stub.n_draw == 1, "the draw executed");
    CHECK(stub.bound_mask == 1u, "unit 0 is the only bound unit (0x%X)",
          stub.bound_mask);
    CHECK(stub.bound_tex[0] == surface,
          "the unit samples the registered surface (%u, want %u)",
          stub.bound_tex[0], surface);
    CHECK(stub.n_texture_create == 0,
          "and nothing was uploaded from guest memory (%d uploads)",
          stub.n_texture_create);

    /* A unit naming the surface the pass is drawing INTO must not alias it:
     * reading a target a pass is writing is undefined on every API. */
    m(M_COLOR_A_OFFSET, TEX_OFFSET);
    draw_triangle();
    CHECK(stub.bound_tex[0] != surface,
          "a unit naming its own render target does not alias it");

    /* The same offset in the other context DMA is a different object. */
    m(M_COLOR_A_OFFSET, 0x90000u);
    bind_texture_unit(RSX_LOCATION_LOCAL, TEX_OFFSET);
    const int before = stub.n_texture_create;
    draw_triangle();
    CHECK(stub.n_texture_create == before + 1 && stub.bound_tex[0] != surface,
          "a unit in the other context uploads instead of aliasing");

    engine_down();
}

/* ---- 2b. the MRT set ----------------------------------------------------- */

static void test_mrt_set(void)
{
    printf("-- MRT set\n");
    engine_up();

    /* Targets B, C and D alongside the A engine_up declared, then MRT3 --
     * the way a deferred pass declares its G-buffer. */
    m(M_CONTEXT_DMA_COLOR_B, DMA_LOCAL);
    m(M_CONTEXT_DMA_COLOR_C, DMA_LOCAL);
    m(M_CONTEXT_DMA_COLOR_D, DMA_LOCAL);
    m(M_COLOR_B_OFFSET, 0x50000u);
    m(M_COLOR_C_OFFSET, 0x60000u);
    m(M_COLOR_D_OFFSET, 0x70000u);
    m(M_COLOR_TARGET, CELL_GCM_SURFACE_TARGET_MRT3);

    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 4,
          "an MRT set registers all four targets (%d)", stub.n_color_create);
    CHECK(stub.n_clear_color == 4,
          "and one CLEAR_SURFACE clears every one of them (%d)",
          stub.n_clear_color);
    CHECK(stub.cleared[0] != stub.cleared[1] &&
          stub.cleared[1] != stub.cleared[2] &&
          stub.cleared[2] != stub.cleared[3] &&
          stub.cleared[0] != stub.cleared[3],
          "four distinct surfaces, not target A four times (%u,%u,%u,%u)",
          stub.cleared[0], stub.cleared[1], stub.cleared[2], stub.cleared[3]);

    draw_triangle();
    CHECK(stub.bound_rt_count == 4 && stub.bound_rt[0] == stub.cleared[0],
          "the draw binds all four, A first (%u bound)", stub.bound_rt_count);
    CHECK(stub.pipeline_rt_count == 4,
          "and its pipeline is built for four attachments (%u)",
          stub.pipeline_rt_count);

    /* A texture unit naming target C must not alias it: reading a target the
     * pass writes is undefined, and an MRT set writes more than one. */
    bind_texture_unit(RSX_LOCATION_LOCAL, 0x60000u);
    const int before = stub.n_texture_create;
    draw_triangle();
    CHECK(stub.n_texture_create == before + 1 &&
          stub.bound_tex[0] != stub.bound_rt[2],
          "a unit naming target C uploads instead of aliasing it");

    /* Back to target A alone: one attachment, and a pipeline of its own,
     * because the attachment count is part of the pipeline key. */
    const int pipelines = stub.n_pipeline_create;
    m(M_COLOR_TARGET, CELL_GCM_SURFACE_TARGET_0);
    draw_triangle();
    CHECK(stub.bound_rt_count == 1 && stub.pipeline_rt_count == 1 &&
          stub.n_pipeline_create == pipelines + 1,
          "target A alone binds one and builds its own pipeline (%u bound, %d)",
          stub.bound_rt_count, stub.n_pipeline_create);

    engine_down();
}

/* ---- 3. the texture cache ------------------------------------------------ */

#ifdef RSX_TEST_EXPECT_TEXTURE_CACHE
_Static_assert(RSX_DRAW_ENGINE_TEXTURE_CACHE == RSX_TEST_EXPECT_TEXTURE_CACHE,
               "the texture cache size given at build time is the one the engine uses");
#endif

static void test_texture_cache(void)
{
    printf("-- texture cache\n");
    engine_up();
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET);
    memset(vm_base + TEX_OFFSET, 0x11, 4 * 4 * 4);

    draw_triangle();
    CHECK(stub.n_texture_create == 1 && stub.n_texture_upload == 1,
          "the first bind uploads the texture");
    const u32 first = stub.last_created_texture;

    draw_triangle();
    draw_triangle();
    CHECK(stub.n_texture_create == 1,
          "a repeat bind in the same frame reuses it (%d uploads)",
          stub.n_texture_create);

    /* The guest rewrites the image in place -- an animated UI, a video frame,
     * a surface the 2D engine wrote. The cache must notice, and it costs one
     * content hash per entry per frame, not one per draw. */
    rsx_draw_engine_present();
    memset(vm_base + TEX_OFFSET, 0x22, 4 * 4 * 4);
    draw_triangle();
    CHECK(stub.n_texture_create == 2 && stub.alive[first] == 0,
          "changed guest bytes are re-decoded and the old resource retired");

    rsx_draw_engine_present();
    draw_triangle();
    CHECK(stub.n_texture_create == 2,
          "unchanged bytes in a later frame do not re-decode");

    /* Fill the cache past its capacity with distinct descriptors, then come
     * back to the first: it must have been evicted, not still resident, and
     * the most recent one must still be there. Returning nothing instead of
     * evicting is what made a recovered scene render as flat geometry. */
    for (u32 i = 0; i < RSX_DRAW_ENGINE_TEXTURE_CACHE; i++) {
        rsx_draw_engine_present();
        bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET + 0x1000u + i * 0x100u);
        draw_triangle();
    }
    CHECK(stub.n_texture_release >= 1,
          "the full cache evicts rather than giving up (%d evictions)",
          stub.n_texture_release);
    const u32 newest = stub.last_created_texture;
    const int creates = stub.n_texture_create;
    draw_triangle();
    CHECK(stub.n_texture_create == creates && stub.bound_tex[0] == newest,
          "the most recently used entry survived");

    rsx_draw_engine_present();
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET);
    draw_triangle();
    CHECK(stub.n_texture_create == creates + 1,
          "the least recently used entry was the one evicted");

    engine_down();
}

/* The cache remembers where each key was last found. Two keys that share a
 * remembered slot (these two offsets do, with every other field equal) must
 * still each find their own entry, however their binds interleave. */
#define TEX_OFFSET_SHARING_MEMO 0x00120100u
static void test_texture_lookup_memo(void)
{
    printf("-- texture lookup memo\n");
    engine_up();
    memset(vm_base + TEX_OFFSET, 0x11, 4 * 4 * 4);
    memset(vm_base + TEX_OFFSET_SHARING_MEMO, 0x33, 4 * 4 * 4);
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET);
    draw_triangle();
    const u32 a = stub.bound_tex[0];
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET_SHARING_MEMO);
    draw_triangle();
    const u32 b = stub.bound_tex[0];
    CHECK(stub.n_texture_create == 2 && a && b && a != b,
          "two keys sharing a memo slot are two entries (%d creates)",
          stub.n_texture_create);

    int wrong = 0;
    for (int i = 0; i < 6; i++) {
        if (i == 3) rsx_draw_engine_present();
        bind_texture_unit(RSX_LOCATION_MAIN, (i & 1) ? TEX_OFFSET_SHARING_MEMO : TEX_OFFSET);
        draw_triangle();
        if (stub.bound_tex[0] != ((i & 1) ? b : a)) wrong++;
    }
    CHECK(stub.n_texture_create == 2 && wrong == 0,
          "interleaved binds each find their own entry (%d creates, %d wrong)",
          stub.n_texture_create, wrong);

    /* A change to one is still seen through the memo. */
    rsx_draw_engine_present();
    memset(vm_base + TEX_OFFSET_SHARING_MEMO, 0x44, 4 * 4 * 4);
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET_SHARING_MEMO);
    draw_triangle();
    CHECK(stub.n_texture_create == 3 && stub.alive[b] == 0,
          "changed bytes behind a memoized entry are re-decoded");
    engine_down();
}

/* A 128x128 A8R8G8B8 linear texture on unit 0: 64 KB, past the size that is
 * hashed in full every frame. */
#define BIG_TEX_OFFSET 0x00100000u
#define BIG_TEX_DIM    128u
#define BIG_TEX_BYTES  (BIG_TEX_DIM * BIG_TEX_DIM * 4u)
static void bind_big_texture(void)
{
    m(M_TEX_UNIT + 0x00, BIG_TEX_OFFSET);
    m(M_TEX_UNIT + 0x04, 2u | (2u << 4) | ((0x85u | 0x20u) << 8) | (1u << 16));
    m(M_TEX_UNIT + 0x0C, 0x80000000u);
    m(M_TEX_UNIT + 0x10, 0xAAE4u);
    m(M_TEX_UNIT + 0x18, (BIG_TEX_DIM << 16) | BIG_TEX_DIM);
    m(0x1840 /* control3: pitch */, BIG_TEX_DIM * 4u);
}

/* Draw once a frame until the cache re-decodes the texture: how many
 * presents that took, or -1 if not within `limit`. */
static int frames_to_notice(int limit)
{
    const int before = stub.n_texture_create;
    for (int f = 0; f <= limit; f++) {
        draw_triangle();
        if (stub.n_texture_create != before) return f;
        rsx_draw_engine_present();
    }
    return -1;
}

static void test_texture_sparse_rehash(void)
{
    printf("-- texture re-hash\n");
    u8* tex = vm_base + BIG_TEX_OFFSET;
    engine_up();
    bind_big_texture();
    memset(tex, 0x11, BIG_TEX_BYTES);
    draw_triangle();
    CHECK(stub.n_texture_create == 1, "the big texture is uploaded");

    /* What the per-frame sparse check sees is noticed in the next frame:
     * a whole rewrite, a byte inside one of the sampled 64-byte blocks (one
     * per 2 KB), a byte of the tail. */
    rsx_draw_engine_present();
    memset(tex, 0x22, BIG_TEX_BYTES);
    CHECK(frames_to_notice(0) == 0, "a rewrite of the whole texture is noticed at once");
    rsx_draw_engine_present();
    tex[3 * 2048 + 5] ^= 0xFF;
    CHECK(frames_to_notice(0) == 0, "a write in a sampled block is noticed at once");
    rsx_draw_engine_present();
    tex[BIG_TEX_BYTES - 1] ^= 0xFF;
    CHECK(frames_to_notice(0) == 0, "a write to the last 64 bytes is noticed at once");

    /* A byte between the sampled blocks waits for the full hash, which comes
     * 8 frames after the last one: the last full hash was the frame above,
     * so this one is seen 7 presents later, and not before. */
    rsx_draw_engine_present();
    tex[3 * 2048 + 100] ^= 0xFF;
    const int late = frames_to_notice(10);
    CHECK(late == 7, "a write between the sampled blocks is noticed by the full hash (%d frames)", late);

    /* A small texture is still hashed in full every frame. */
    rsx_draw_engine_present();
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET);
    draw_triangle();
    rsx_draw_engine_present();
    vm_base[TEX_OFFSET + 37] ^= 0xFF;
    CHECK(frames_to_notice(0) == 0, "a small texture is hashed in full every frame");
    engine_down();

    /* PS3RECOMP_ENG_TEXHASH_FULL=1: the full hash every frame, as before. */
    setenv("PS3RECOMP_ENG_TEXHASH_FULL", "1", 1);
    engine_up();
    bind_big_texture();
    draw_triangle();
    rsx_draw_engine_present();
    tex[5 * 2048 + 100] ^= 0xFF;
    CHECK(frames_to_notice(0) == 0, "PS3RECOMP_ENG_TEXHASH_FULL=1 hashes everything every frame");
    engine_down();
    unsetenv("PS3RECOMP_ENG_TEXHASH_FULL");
}

/* ---- 4. the pipeline key ------------------------------------------------- */

/* A block-compressed volume (dimension 3, DXT) goes up slice by slice as a
 * 3D texture. A retail title's explosion smoke is a 256x256x16 DXT5 volume;
 * uploaded as the 2D image its first 64 KB make, it drew dark squares. */
#define VOL_MIPS 3
#define VOL_SLICES 8
static struct {
    int n_create, n_upload;
    u32 depth, row_bytes[VOL_MIPS];
    u8 slice[VOL_MIPS][VOL_SLICES][128];   /* the first bytes of each slice's upload */
} g_vol;

static u32 stub_texture_create_3d(void* u, rsx_be_format f, u32 w, u32 h, u32 depth,
                                  u32 mips, u32 remap, u32 rsx_fmt)
{
    g_vol.n_create++;
    g_vol.depth = depth;
    return stub_texture_create(u, f, w, h, mips, 1, remap, rsx_fmt);
}

static void stub_texture_upload_3d(void* u, u32 t, u32 z, u32 mip, u32 w, u32 h,
                                   const void* src, u32 row_bytes)
{
    (void)u; (void)t; (void)w;
    g_vol.n_upload++;
    if (mip >= VOL_MIPS || z >= VOL_SLICES || !src) return;
    g_vol.row_bytes[mip] = row_bytes;
    const u32 bytes = row_bytes * ((h + 3u) / 4u);   /* one slice of block rows */
    memcpy(g_vol.slice[mip][z], src, bytes < 128u ? bytes : 128u);
}

/* Block i of slice z of level m, as the volume's guest bytes mark it. */
static int volume_block_is(u32 m, u32 z, u32 i, u32 block_bytes)
{
    const u8* b = g_vol.slice[m][z] + i * block_bytes;
    return b[0] == (u8)(0xA0u + m * 0x10u + z) && b[1] == (u8)i;
}

/* Lay level m (w x h blocks, d slices) out at `at` in VTC order (power-of-two
 * sides) or slice after slice, each block marked with its level, slice and
 * index. Returns the level's size. */
static u32 volume_level(u32 at, u32 m, u32 blocks, u32 d, u32 block_bytes, int vtc)
{
    const u32 full = d & ~3u;
    for (u32 z = 0; z < d; z++)
        for (u32 i = 0; i < blocks; i++) {
            u32 n = z * blocks + i;
            if (vtc) {
                const u32 group = z < full ? z & ~3u : full, stride = z < full ? 4u : d - full;
                n = group * blocks + i * stride + (z - group);
            }
            vm_base[at + n * block_bytes]      = (u8)(0xA0u + m * 0x10u + z);
            vm_base[at + n * block_bytes + 1u] = (u8)i;
        }
    return blocks * d * block_bytes;
}

static void bind_volume(u32 fmt, u32 w, u32 h, u32 depth, u32 mips)
{
    m(M_TEX_UNIT + 0x00, TEX_OFFSET);
    m(M_TEX_UNIT + 0x04, 2u | (3u << 4) | (fmt << 8) | (mips << 16));   /* main, 3D */
    m(M_TEX_UNIT + 0x0C, 0x80000000u);
    m(M_TEX_UNIT + 0x10, 0xAAE4u);
    m(M_TEX_UNIT + 0x18, (w << 16) | h);
    m(0x1840 /* control3 */, depth << 20);
}

static void test_compressed_volume(void)
{
    printf("-- compressed volume\n");
    rsx_draw_backend be = g_stub_backend;
    be.texture_create_3d = stub_texture_create_3d;
    be.texture_upload_3d = stub_texture_upload_3d;

    /* 8x8x6 DXT5: four blocks a slice. Power-of-two sides, so VTC order:
     * slices 0-3 interleaved block by block, then 4-5 the same way. */
    engine_up_with(&be);
    memset(&g_vol, 0, sizeof g_vol);
    memset(vm_base + TEX_OFFSET, 0, 0x1000);
    volume_level(TEX_OFFSET, 0, 4, 6, 16, 1);
    bind_volume(0x88, 8, 8, 6, 1);
    draw_triangle();
    int ok = g_vol.n_create == 1 && g_vol.depth == 6 && g_vol.n_upload == 6 && g_vol.row_bytes[0] == 32;
    for (u32 z = 0; z < 6 && ok; z++)
        for (u32 i = 0; i < 4; i++) ok &= volume_block_is(0, z, i, 16);
    CHECK(ok, "a power-of-two DXT5 volume goes up as 6 slices out of VTC order "
              "(%d created, depth %u, %d uploads, row %u)",
          g_vol.n_create, g_vol.depth, g_vol.n_upload, g_vol.row_bytes[0]);
    engine_down();

    /* 12x4x2: not a power of two, so slice after slice as they lie. */
    engine_up_with(&be);
    memset(&g_vol, 0, sizeof g_vol);
    memset(vm_base + TEX_OFFSET, 0, 0x1000);
    volume_level(TEX_OFFSET, 0, 3, 2, 16, 0);
    bind_volume(0x88, 12, 4, 2, 1);
    draw_triangle();
    ok = g_vol.n_create == 1 && g_vol.n_upload == 2 && g_vol.row_bytes[0] == 48;
    for (u32 z = 0; z < 2 && ok; z++)
        for (u32 i = 0; i < 3; i++) ok &= volume_block_is(0, z, i, 16);
    CHECK(ok, "a non-power-of-two DXT5 volume goes up slice after slice "
              "(%d created, %d uploads, row %u)",
          g_vol.n_create, g_vol.n_upload, g_vol.row_bytes[0]);
    engine_down();

    /* 16x16x8 DXT1 with three levels: 16 blocks x 8 slices (two groups of
     * four), 4 blocks x 4 slices (one group), 1 block x 2 slices (a group of
     * two), each level in VTC order after the one before. */
    engine_up_with(&be);
    memset(&g_vol, 0, sizeof g_vol);
    memset(vm_base + TEX_OFFSET, 0, 0x1000);
    u32 at = TEX_OFFSET;
    at += volume_level(at, 0, 16, 8, 8, 1);
    at += volume_level(at, 1, 4, 4, 8, 1);
    volume_level(at, 2, 1, 2, 8, 1);
    bind_volume(0x86, 16, 16, 8, 3);
    draw_triangle();
    static const u32 blocks[VOL_MIPS] = {16, 4, 1}, slices[VOL_MIPS] = {8, 4, 2}, rows[VOL_MIPS] = {32, 16, 8};
    ok = g_vol.n_create == 1 && g_vol.n_upload == 8 + 4 + 2;
    for (u32 lv = 0; lv < VOL_MIPS && ok; lv++) {
        ok &= g_vol.row_bytes[lv] == rows[lv];
        for (u32 z = 0; z < slices[lv]; z++)
            for (u32 i = 0; i < blocks[lv]; i++) ok &= volume_block_is(lv, z, i, 8);
    }
    CHECK(ok, "a DXT1 volume's every level goes up out of its own VTC order "
              "(%d created, %d uploads)", g_vol.n_create, g_vol.n_upload);
    engine_down();
}

static void test_pipeline_key(void)
{
    printf("-- pipeline key\n");

    /* The key over the render state directly: what must and must not change
     * it. The alpha REFERENCE lives in the fragment constant block, so a
     * title fading something out must not compile a pipeline per frame. */
    rsx_be_render_state a;
    memset(&a, 0, sizeof a);
    a.alpha_test_enable = 1;
    a.alpha_func = 0x0204;
    a.alpha_ref_raw = 0x40;
    a.depth_func = 0x0201;
    const u64 base = rsx_draw_engine_hash_render_state(&a, 1469598103934665603ull);

    rsx_be_render_state b = a;
    b.alpha_ref_raw = 0xC0;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) == base,
          "the alpha reference is not part of the key");

    b = a; b.alpha_func = 0x0202;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) != base,
          "the alpha compare mode is");

    b = a; b.depth_func = 0x0203;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) != base,
          "so is the depth compare mode");

    b = a; b.color_mask = 0x01010101u;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) != base,
          "so is the colour mask");

    b = a; b.rt_fp16 = 1;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) != base,
          "so is an FP16 render target");

    b = a; b.depth_bounds_test = 1;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) != base,
          "so is the depth bounds test");

    /* MRT targets 1..3 carry their own colour mask (COLOR_MASK_MRT, 0x0370)
     * and blend enable (BLEND_ENABLE_MRT, 0x036C). inFAMOUS 2's light volumes
     * add into target 0 with targets 1 and 2 masked off; giving them target
     * 0's state added every light into the G-buffer. */
    b = a; b.color_mask_mrt = 0x0DF0u;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) != base,
          "so is the MRT colour mask");

    b = a; b.blend_mrt = 0x2u;
    CHECK(rsx_draw_engine_hash_render_state(&b, 1469598103934665603ull) != base,
          "so is the MRT blend enable");

    /* And through the engine: transform constants change every draw of every
     * frame, and must not multiply pipelines. */
    engine_up();
    draw_triangle();
    CHECK(stub.n_pipeline_create == 1, "the first draw builds a pipeline");

    for (u32 i = 0; i < 8; i++) {
        m(M_VP_UPLOAD_CONST_ID, i);
        for (u32 w = 0; w < 4; w++) m(M_VP_UPLOAD_CONST + w * 4, 0x3F800000u + i);
        draw_triangle();
    }
    CHECK(stub.n_pipeline_create == 1,
          "changing transform constants does not (%d pipelines)",
          stub.n_pipeline_create);

    /* The stencil reference is encoder state, not pipeline state. */
    m(M_STENCIL_FUNC_REF, 0x7Fu);
    draw_triangle();
    CHECK(stub.n_pipeline_create == 1 && stub.stencil_ref == 0x7Fu,
          "nor does the stencil reference, which reaches the encoder (%u)",
          stub.stencil_ref);

    /* The depth bounds test is pipeline state; its bounds are not. A deferred
     * renderer draws its lights in [0, 0.999984] and its sky in
     * [0.999984, 1] with the same programs. */
    m(M_DEPTH_BOUNDS_ENABLE, 1u);
    draw_triangle();
    CHECK(stub.n_pipeline_create == 2,
          "enabling the depth bounds test builds another pipeline (%d)",
          stub.n_pipeline_create);
    m(M_DEPTH_BOUNDS_MIN, 0x00000000u);      /* 0.0  */
    m(M_DEPTH_BOUNDS_MAX, 0x3F7FFEF9u);      /* 0.999984 */
    draw_triangle();
    CHECK(stub.depth_bounds[0] == 0.0f && stub.depth_bounds[1] > 0.99998f &&
          stub.depth_bounds[1] < 0.99999f,
          "the bounds reach the backend as floats (%g, %g)",
          stub.depth_bounds[0], stub.depth_bounds[1]);
    m(M_DEPTH_BOUNDS_MIN, 0x3F7FFEF9u);
    m(M_DEPTH_BOUNDS_MAX, 0x3F800000u);      /* 1.0  */
    draw_triangle();
    CHECK(stub.n_pipeline_create == 2 && stub.depth_bounds[1] == 1.0f,
          "and moving them does not build a pipeline (%d)",
          stub.n_pipeline_create);
    m(M_DEPTH_BOUNDS_ENABLE, 0u);

    /* The decode carries the two MRT registers through to the backend. */
    m(0x0370, 0x0DF0);
    m(0x036C, 0x2);
    draw_triangle();
    CHECK(stub.pipeline_rs.color_mask_mrt == 0x0DF0u && stub.pipeline_rs.blend_mrt == 0x2u,
          "the pipeline is built with COLOR_MASK_MRT and BLEND_ENABLE_MRT");

    engine_down();
}

/* ---- 5. restart cuts and topology expansion ------------------------------ */

static void test_restart_expansion(void)
{
    printf("-- restart cuts\n");

    /* Eight strip vertices with the guest's restart sentinel after the
     * fourth. Without the cut the expansion joins the two runs with two
     * triangles that were never in the mesh -- upstream's "exploded spiky
     * mesh that occluded the scene". */
    const u32 cuts[1] = { 4 };
    u32 idx[64];

    const u32 whole = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_TRIANGLE_STRIP, 8, NULL, 0);
    const u32 cut = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_TRIANGLE_STRIP, 8, cuts, 1);
    CHECK(whole == (8 - 2) * 3, "an uncut strip of 8 is 6 triangles (%u)", whole);
    CHECK(cut == (4 - 2) * 3 * 2,
          "a strip cut in half is two runs of 2 triangles (%u)", cut);

    memset(idx, 0xFF, sizeof idx);
    rsx_draw_engine_write_topology_indices(RSX_PRIMITIVE_TRIANGLE_STRIP, 8,
                                           cuts, 1, NULL, idx);
    int spans = 0;
    for (u32 t = 0; t < cut / 3; t++) {
        int below = 0, above = 0;
        for (u32 k = 0; k < 3; k++)
            if (idx[t * 3 + k] < 4) below++; else above++;
        if (below && above) spans = 1;
    }
    CHECK(!spans, "no triangle spans the cut");

    /* Winding alternates per triangle within a segment, and each segment
     * starts over: a strip's second triangle swaps its first two vertices. */
    CHECK(idx[0] == 0 && idx[1] == 1 && idx[2] == 2,
          "strip triangle 0 is 0,1,2 (%u,%u,%u)", idx[0], idx[1], idx[2]);
    CHECK(idx[3] == 2 && idx[4] == 1 && idx[5] == 3,
          "strip triangle 1 swaps to 2,1,3 (%u,%u,%u)", idx[3], idx[4], idx[5]);
    CHECK(idx[6] == 4 && idx[7] == 5 && idx[8] == 6,
          "the segment after the cut starts its winding again (%u,%u,%u)",
          idx[6], idx[7], idx[8]);

    /* Fans and quads are cut the same way. */
    const u32 fan = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_TRIANGLE_FAN, 8, cuts, 1);
    CHECK(fan == (4 - 2) * 3 * 2, "a cut fan is two runs of 2 triangles (%u)", fan);
    rsx_draw_engine_write_topology_indices(RSX_PRIMITIVE_TRIANGLE_FAN, 8,
                                           cuts, 1, NULL, idx);
    CHECK(idx[0] == 0 && idx[3] == 0 && idx[6] == 4 && idx[9] == 4,
          "each fan segment fans around its own first vertex");

    const u32 quads = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_QUADS, 8, NULL, 0);
    CHECK(quads == 12, "two quads are four triangles (%u)", quads);

    /* A quad strip advances two vertices per quad, so eight vertices are
     * three quads whole and one quad per half once the strip is cut. */
    const u32 qstrip = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_QUAD_STRIP, 8, NULL, 0);
    const u32 qstrip_cut = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_QUAD_STRIP, 8, cuts, 1);
    CHECK(qstrip == 3 * 6, "an uncut quad strip of 8 is three quads (%u)", qstrip);
    CHECK(qstrip_cut == 2 * 6,
          "a quad strip cut in half is one quad per half (%u)", qstrip_cut);

    memset(idx, 0xFF, sizeof idx);
    rsx_draw_engine_write_topology_indices(RSX_PRIMITIVE_QUAD_STRIP, 8,
                                           cuts, 1, NULL, idx);
    CHECK(idx[0] == 0 && idx[1] == 1 && idx[2] == 2 &&
          idx[3] == 1 && idx[4] == 3 && idx[5] == 2,
          "a quad is split along the diagonal between its pairs "
          "(%u,%u,%u %u,%u,%u)", idx[0], idx[1], idx[2], idx[3], idx[4], idx[5]);
    CHECK(idx[6] == 4 && idx[7] == 5 && idx[8] == 6,
          "the segment after the cut pairs from its own first vertex "
          "(%u,%u,%u)", idx[6], idx[7], idx[8]);
    spans = 0;
    for (u32 t = 0; t < qstrip_cut / 3; t++) {
        int below = 0, above = 0;
        for (u32 k = 0; k < 3; k++)
            if (idx[t * 3 + k] < 4) below++; else above++;
        if (below && above) spans = 1;
    }
    CHECK(!spans, "and no quad spans the cut");

    /* A polygon is a fan around its own first vertex, and a cut starts a
     * second polygon rather than joining the two. */
    const u32 poly = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_POLYGON, 5, NULL, 0);
    const u32 poly_cut = rsx_draw_engine_topology_index_count(
        RSX_PRIMITIVE_POLYGON, 8, cuts, 1);
    CHECK(poly == (5 - 2) * 3, "a pentagon is three triangles (%u)", poly);
    CHECK(poly_cut == (4 - 2) * 3 * 2,
          "a cut polygon is two runs of 2 triangles (%u)", poly_cut);

    memset(idx, 0xFF, sizeof idx);
    rsx_draw_engine_write_topology_indices(RSX_PRIMITIVE_POLYGON, 8,
                                           cuts, 1, NULL, idx);
    CHECK(idx[0] == 0 && idx[1] == 1 && idx[2] == 2 &&
          idx[3] == 0 && idx[4] == 2 && idx[5] == 3,
          "the first polygon fans around vertex 0 (%u,%u,%u %u,%u,%u)",
          idx[0], idx[1], idx[2], idx[3], idx[4], idx[5]);
    CHECK(idx[6] == 4 && idx[9] == 4,
          "the one after the cut fans around vertex 4 (%u, %u)", idx[6], idx[9]);

    /* An occurrence-to-unique map is applied to every emitted index, which is
     * what lets a remapped draw share one uploaded vertex per reference. */
    u32 remap[8];
    for (u32 i = 0; i < 8; i++) remap[i] = 7u - i;
    rsx_draw_engine_write_topology_indices(RSX_PRIMITIVE_TRIANGLES, 6,
                                           NULL, 0, remap, idx);
    CHECK(idx[0] == 7 && idx[5] == 2, "the remap is applied to every index");
}

/* ---- 6. what reaches the backend as an indexed draw ---------------------- */

static void test_indexed_draws(void)
{
    printf("-- indexed draws\n");
    engine_up();

    /* A triangle list of distinct vertices has nothing to share, so it is
     * drawn straight. */
    draw_triangle();
    CHECK(stub.draw_indices == 0 && stub.draw_vertices == 3,
          "a triangle list of distinct vertices is not indexed (%u verts, %u indices)",
          stub.draw_vertices, stub.draw_indices);

    /* A strip is expanded into a triangle list through an INDEX buffer: six
     * vertices become twelve indices over six uploaded vertices, rather than
     * twelve duplicated ones. */
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLE_STRIP);
    m(M_DRAW_ARRAYS, 0u | ((6u - 1u) << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_indices == (6 - 2) * 3 && stub.draw_vertices == 6,
          "a strip is indexed, not duplicated (%u verts, %u indices)",
          stub.draw_vertices, stub.draw_indices);

    /* Only the attributes the program reads are fetched, so the stride is the
     * layout's rather than all sixteen registers. The built-in program reads
     * every register, so this is the full one; a guest program that reads two
     * would halve it. */
    CHECK(stub.draw_stride == 16u * 16u,
          "the built-in program's layout is all sixteen attributes (%u bytes)",
          stub.draw_stride);

    /* Quads have no host equivalent and become an indexed triangle list. */
    m(M_BEGIN_END, RSX_PRIMITIVE_QUADS);
    m(M_DRAW_ARRAYS, 0u | ((8u - 1u) << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_topology == RSX_TOPOLOGY_TRIANGLES &&
          stub.draw_indices == 12,
          "two quads become twelve triangle indices (%u)", stub.draw_indices);

    /* So do quad strips and polygons, the two the engine used to drop. Six
     * quad-strip vertices are two quads, and a five-vertex polygon is a fan
     * of three triangles. */
    m(M_BEGIN_END, RSX_PRIMITIVE_QUAD_STRIP);
    m(M_DRAW_ARRAYS, 0u | ((6u - 1u) << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_topology == RSX_TOPOLOGY_TRIANGLES &&
          stub.draw_indices == 12 && stub.draw_vertices == 6,
          "a quad strip of six becomes twelve indices over six vertices "
          "(%u verts, %u indices)", stub.draw_vertices, stub.draw_indices);

    m(M_BEGIN_END, RSX_PRIMITIVE_POLYGON);
    m(M_DRAW_ARRAYS, 0u | ((5u - 1u) << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_topology == RSX_TOPOLOGY_TRIANGLES &&
          stub.draw_indices == 9 && stub.draw_vertices == 5,
          "a five-vertex polygon becomes nine indices (%u verts, %u indices)",
          stub.draw_vertices, stub.draw_indices);

    /* Points and lines are drawn as they are, in the order they arrived: an
     * index buffer would be pointless and collapsing repeats would reorder
     * them. */
    m(M_BEGIN_END, RSX_PRIMITIVE_LINES);
    m(M_DRAW_ARRAYS, 0u | ((4u - 1u) << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_topology == RSX_TOPOLOGY_LINES && stub.draw_indices == 0 &&
          stub.draw_vertices == 4,
          "lines pass through unindexed (%u verts, %u indices)",
          stub.draw_vertices, stub.draw_indices);

    m(M_BEGIN_END, RSX_PRIMITIVE_POINTS);
    m(M_DRAW_ARRAYS, 0u | ((2u - 1u) << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_topology == RSX_TOPOLOGY_POINTS && stub.draw_vertices == 2,
          "so do points (%u verts)", stub.draw_vertices);

    /* A group holds any number of packets, each of at most 256. The engine
     * keeps 256 ranges, so the packets of one long draw have to become one. */
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    for (u32 i = 0; i < 300u; i++) m(M_DRAW_ARRAYS, (i * 3u) | (2u << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_vertices == 900u,
          "300 packets of one draw are all drawn (%u of 900 verts)", stub.draw_vertices);

    for (u32 i = 0; i < 900u; i++) {
        vm_base[TEX_OFFSET + i * 2u]      = (u8)(i >> 8);
        vm_base[TEX_OFFSET + i * 2u + 1u] = (u8)i;
    }
    m(0x181C, TEX_OFFSET);                                 /* index array offset */
    m(0x1820, 1u | (1u << 4));                             /* main memory, 16-bit */
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    for (u32 i = 0; i < 300u; i++) m(0x1824, (i * 3u) | (2u << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_vertices == 900u,
          "and so are 300 packets of indices (%u of 900 verts)", stub.draw_vertices);

    /* Ranges with a gap between them stay apart. */
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    m(M_DRAW_ARRAYS, 0u | (2u << 24));
    m(M_DRAW_ARRAYS, 6u | (2u << 24));
    m(M_BEGIN_END, 0u);
    CHECK(stub.draw_vertices == 6u, "two ranges with a gap draw six vertices (%u)", stub.draw_vertices);

    engine_down();
}

/* ---- 7. the guest scissor ------------------------------------------------ */

static void test_scissor(void)
{
    printf("-- scissor\n");
    engine_up();

    draw_triangle();
    CHECK(stub.scissor[2] == 256 && stub.scissor[3] == 256,
          "an unwritten scissor register is the whole surface (%ux%u)",
          stub.scissor[2], stub.scissor[3]);

    m(M_SCISSOR_H, (64u << 16) | 16u);
    m(M_SCISSOR_V, (32u << 16) | 8u);
    draw_triangle();
    CHECK(stub.scissor[0] == 16 && stub.scissor[1] == 8 &&
          stub.scissor[2] == 64 && stub.scissor[3] == 32,
          "a guest scissor narrows it (%u,%u %ux%u)",
          stub.scissor[0], stub.scissor[1], stub.scissor[2], stub.scissor[3]);

    m(M_SCISSOR_H, (4096u << 16) | 0u);
    m(M_SCISSOR_V, (4096u << 16) | 0u);
    draw_triangle();
    CHECK(stub.scissor[2] == 256 && stub.scissor[3] == 256,
          "a scissor larger than the surface is clipped to it (%ux%u)",
          stub.scissor[2], stub.scissor[3]);

    /* A scissor the game WROTE with a zero width or height is empty and clips
     * everything. The backend reads a zero rectangle as "no scissor", so the
     * engine must drop the draw rather than hand it one: a game's empty gauge
     * fill is a long quad cut down to nothing, and drawn unclipped it ran
     * across the screen. */
    int before = stub.n_draw;
    m(M_SCISSOR_H, (0u << 16) | 100u);
    m(M_SCISSOR_V, (32u << 16) | 8u);
    draw_triangle();
    CHECK(stub.n_draw == before, "a written zero-width scissor draws nothing (%d draws)",
          stub.n_draw - before);

    before = stub.n_draw;
    m(M_SCISSOR_H, (64u << 16) | 16u);
    m(M_SCISSOR_V, (0u << 16) | 8u);
    draw_triangle();
    CHECK(stub.n_draw == before, "a written zero-height scissor draws nothing (%d draws)",
          stub.n_draw - before);

    before = stub.n_draw;
    m(M_SCISSOR_H, (10u << 16) | 300u);   /* wholly right of the 256-wide target */
    m(M_SCISSOR_V, (32u << 16) | 8u);
    draw_triangle();
    CHECK(stub.n_draw == before, "a scissor outside the target draws nothing (%d draws)",
          stub.n_draw - before);

    before = stub.n_draw;
    m(M_SCISSOR_H, (64u << 16) | 16u);
    m(M_SCISSOR_V, (32u << 16) | 8u);
    draw_triangle();
    CHECK(stub.n_draw == before + 1 && stub.scissor[2] == 64,
          "a real scissor after an empty one draws again (%d draws, %u wide)",
          stub.n_draw - before, stub.scissor[2]);
    engine_down();

    /* Never written is not empty: the register reads 0 and means no scissor. */
    engine_up();
    draw_triangle();
    CHECK(stub.n_draw == 1 && stub.scissor[2] == 256 && stub.scissor[3] == 256,
          "a never-written scissor still draws, over the whole surface (%d draws, %ux%u)",
          stub.n_draw, stub.scissor[2], stub.scissor[3]);
    engine_down();

    /* One register written with a real size and the other never written: not
     * an empty scissor, so the draw is kept (and unclipped, as before). */
    engine_up();
    m(M_SCISSOR_H, (64u << 16) | 16u);
    draw_triangle();
    CHECK(stub.n_draw == 1 && stub.scissor[2] == 256 && stub.scissor[3] == 256,
          "only the horizontal scissor written, non-empty: still drawn (%d draws, %ux%u)",
          stub.n_draw, stub.scissor[2], stub.scissor[3]);
    engine_down();
}

/* ---- 7b. the objects bound to the subchannels ------------------------------ */

/* The subchannel is a binding slot: SET_OBJECT (method 0) binds an object to
 * it. Where subchannel k and subchannel 0 are both bound, k is 3D if it holds
 * the same object and keeps its own bank if not. Otherwise libgcm's layout
 * holds (rsx_subchannel.h): only subchannel 0 is 3D. A 2D or transfer engine's
 * methods share offsets with NV4097 state (NV3062's pitch and offsets,
 * 0x0304-0x030C, are the 3D alpha test enable, function and reference):
 * stripped into the 3D bank, a transfer between two draws switched the alpha
 * test off and alpha-tested sprites drew as black boxes. Both GCM_SUBCH1_2D and
 * GCM_SUBCH_UNBOUND_3D are read once into statics, so only the default routing
 * is tested here. The handles are arbitrary: only whether two of them are equal
 * matters. */
#define OBJ_3D    0x0000A3D0u
#define OBJ_2D    0x0000B2D0u

static void alpha_on_state(void)
{
    m(M_ALPHA_TEST_ENABLE, 1u);
    m(M_ALPHA_FUNC, 0x0206u);                  /* GEQUAL */
    m(M_ALPHA_REF, 0x80u);
}

/* Methods at the NV3062 offsets on subchannel `sc`. */
static void write_2d_state(u32 sc)
{
    m((sc << 13) | 0x0300, 0xBu);              /* SET_COLOR_FORMAT */
    m((sc << 13) | 0x0304, 0xCu);              /* SET_PITCH */
    m((sc << 13) | 0x0308, 0x00010001u);       /* SET_OFFSET_SOURCE */
    m((sc << 13) | 0x030C, 0x00010004u);       /* SET_OFFSET_DESTIN */
}

/* With the alpha test on, subchannel `sc`'s NV3062-offset methods and its
 * ALPHA_TEST_ENABLE = 0 must both leave the draw on the same pipeline. */
static void check_own_bank(u32 sc, const char* what)
{
    alpha_on_state();
    draw_triangle();
    const u32 on = stub.bound_pipeline;
    write_2d_state(sc);
    draw_triangle();
    CHECK(stub.bound_pipeline == on,
          "%s: NV3062 methods on subchannel %u leave the alpha test alone", what, sc);
    m((sc << 13) | M_ALPHA_TEST_ENABLE, 0u);
    draw_triangle();
    CHECK(stub.bound_pipeline == on,
          "%s: subchannel %u's ALPHA_TEST_ENABLE does not reach NV4097", what, sc);
}

/* With the alpha test on, subchannel `sc`'s ALPHA_TEST_ENABLE = 0 must reach
 * the 3D state. */
static void check_3d(u32 sc, const char* what)
{
    alpha_on_state();
    draw_triangle();
    const u32 on = stub.bound_pipeline;
    m((sc << 13) | M_ALPHA_TEST_ENABLE, 0u);
    draw_triangle();
    CHECK(stub.bound_pipeline != on,
          "%s: subchannel %u's ALPHA_TEST_ENABLE reaches NV4097", what, sc);
}

static void test_2d_subchannels(void)
{
    printf("-- subchannels: bound objects, else libgcm's layout\n");

    /* Subchannel 0 is the 3D object; 1..6 each have a different object.
     * Subchannel 7 is not tested: its methods are all >= 0xE000, which take the
     * driver-method early return before any binding logic. */
    engine_up();
    alpha_on_state();
    draw_triangle();
    CHECK(stub.pipeline_rs.alpha_test_enable == 1 && stub.pipeline_rs.alpha_func == 0x0206u &&
          stub.pipeline_rs.alpha_ref_raw == 0x80u,
          "the 3D alpha test is on (%u, func 0x%X, ref 0x%X)",
          stub.pipeline_rs.alpha_test_enable, stub.pipeline_rs.alpha_func,
          stub.pipeline_rs.alpha_ref_raw);
    m((0u << 13) | 0x0000, OBJ_3D);
    for (u32 sc = 1; sc <= 6; sc++) m((sc << 13) | 0x0000, OBJ_2D + sc);
    for (u32 sc = 1; sc <= 6; sc++) check_own_bank(sc, "bound to another object");
    check_3d(0, "subchannel 0");
    engine_down();

    /* A subchannel bound to the same object as subchannel 0 is 3D; rebound to
     * another object it stops, and bound back it is 3D again. */
    engine_up();
    m((0u << 13) | 0x0000, OBJ_3D);
    m((2u << 13) | 0x0000, OBJ_3D);
    check_3d(2, "bound to subchannel 0's object");
    m((2u << 13) | 0x0000, OBJ_2D);
    check_own_bank(2, "rebound to another object");
    m((2u << 13) | 0x0000, OBJ_3D);
    check_3d(2, "bound back to subchannel 0's object");
    engine_down();

    /* No SET_OBJECT seen at all, which is what the HLE init gives: libgcm's
     * layout. */
    engine_up();
    check_own_bank(1, "unbound");
    check_own_bank(2, "unbound");
    check_own_bank(3, "unbound");
    engine_down();

    /* Bound, but subchannel 0 never was: there is nothing to compare with, so
     * libgcm's layout again. A title binding its 2D objects itself must not
     * put their methods back on the 3D state. */
    engine_up();
    m((2u << 13) | 0x0000, OBJ_2D);
    m((4u << 13) | 0x0000, OBJ_2D + 4u);
    m((1u << 13) | 0x0000, OBJ_2D + 1u);
    check_own_bank(2, "bound, subchannel 0 not bound");
    check_own_bank(4, "bound, subchannel 0 not bound");
    check_own_bank(1, "bound, subchannel 0 not bound");
    engine_down();

    /* Subchannel 0 bound, subchannel k not: libgcm's layout too. */
    engine_up();
    m((0u << 13) | 0x0000, OBJ_3D);
    check_own_bank(3, "subchannel 0 bound, this one not");
    check_own_bank(1, "subchannel 0 bound, this one not");
    engine_down();
}

/* ---- 8. the presented pixel ---------------------------------------------- */

static void test_readback(void)
{
    printf("-- readback\n");
    engine_up();
    m(M_CLEAR_BUFFERS, 0xF0u);
    rsx_draw_engine_present();
    CHECK(stub.n_present == 1, "the flip presented a surface");
    CHECK(rsx_draw_engine_readback_center() == 0x44112233u,
          "the presented pixel comes back as A8R8G8B8 (0x%08X)",
          rsx_draw_engine_readback_center());
    engine_down();
}

static void test_queued_flip_buffer(void)
{
    engine_up();
    m(M_COLOR_A_PITCH, 1024u);
    draw_triangle();
    u32 first = stub.bound_rt[0];
    rsx_draw_engine_set_display_buffer(0, RSX_LOCATION_LOCAL, 0x40000, 1024, 256, 256);
    m(M_COLOR_A_OFFSET, 0x60000);
    draw_triangle();
    u32 second = stub.bound_rt[0];
    rsx_draw_engine_set_display_buffer(1, RSX_LOCATION_LOCAL, 0x60000, 1024, 256, 256);
    rsx_draw_engine_present_buffer(0);
    CHECK(presented_surface == first, "queued flip selects first buffer over current target");
    rsx_draw_engine_present_buffer(1);
    CHECK(presented_surface == second && first != second, "queued flip selects second buffer");
    rsx_draw_engine_present();
    CHECK(presented_surface == second, "host present retains last queued buffer");
    int presents = stub.n_present;
    rsx_draw_engine_note_flip(0);
    CHECK(stub.n_present == presents, "noting a flip does not present");
    rsx_draw_engine_present();
    CHECK(presented_surface == first, "host present follows the noted flip");

    /* A display buffer no draw targets, filled by shrinking a surface 2:1 from
     * texel (1, 1): the flip shows that surface, not the one bound by then. */
    rsx_draw_engine_set_display_buffer(2, RSX_LOCATION_LOCAL, 0x90000, 512, 128, 128);
    rsx_draw_engine_present_buffer(2);
    CHECK(presented_surface == second, "with no copy seen, the bound surface is all there is");
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, 0x40000 + 1024 + 4, 1024, 255, 255);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x90000, 512, 128, 128);
    rsx_draw_engine_present_buffer(2);
    CHECK(presented_surface == first, "a shrunken copy presents the surface it was made from");
    /* A transfer that reads no surface, or only its middle, changes nothing. */
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, 0x60000 + 64 * 1024, 1024, 16, 16);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x90000, 512, 16, 16);
    rsx_draw_engine_guest_read(RSX_LOCATION_MAIN, 0x60000, 1024, 16, 16);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x90000, 512, 16, 16);
    rsx_draw_engine_present_buffer(2);
    CHECK(presented_surface == first, "other transfers into the buffer leave that as it is");
    engine_down();
}

/* A 2D transfer reads and writes guest memory; the pixels it touches live in
 * the engine's surfaces, so they are synced both ways around it. */
static void test_transfer_coherence(void)
{
    printf("-- transfer coherence\n");
    engine_up();
    m(M_COLOR_A_PITCH, 1024u);                 /* 256 pixels of A8R8G8B8 */
    draw_triangle();
    const u32 surface = stub.bound_rt[0];

    /* The guest wrote A,R,G,B bytes at (2,3): they reach the surface as R,G,B,A. */
    u8* px = vm_base + GUEST_LOCAL_EA + 0x40000u + 3u * 1024u + 2u * 4u;
    px[0] = 0x80; px[1] = 0x01; px[2] = 0x02; px[3] = 0x03;
    memset(&g_written, 0, sizeof g_written);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x40000u + 3u * 1024u + 2u * 4u,
                                1024u, 5u, 4u);
    CHECK(g_written.n == 1 && g_written.surface == surface,
          "a transfer into a surface's bytes is pushed to that surface");
    CHECK(g_written.x == 2 && g_written.y == 3 && g_written.w == 5 && g_written.h == 4,
          "at the rectangle the bytes describe (%u,%u %ux%u)",
          g_written.x, g_written.y, g_written.w, g_written.h);
    CHECK(g_written.first[0] == 0x01 && g_written.first[1] == 0x02 &&
          g_written.first[2] == 0x03 && g_written.first[3] == 0x80,
          "A8R8G8B8 guest bytes arrive as R,G,B,A");

    /* Another pitch lays the rows out elsewhere, and other memory is not a surface. */
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x40000u, 2048u, 4u, 4u);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_MAIN, 0x40000u, 1024u, 4u, 4u);
    CHECK(g_written.n == 1, "a different pitch or memory space touches no surface");

    /* A transfer reading a surface's bytes gets the GPU's pixels first. */
    u8* rd = vm_base + GUEST_LOCAL_EA + 0x40000u + 1024u;
    memset(rd, 0, 8);
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, 0x40000u + 1024u, 1024u, 2u, 1u);
    CHECK(rd[0] == 0x44 && rd[1] == 0x11 && rd[2] == 0x22 && rd[3] == 0x33 &&
          rd[4] == 0x44 && rd[7] == 0x33,
          "the surface's R,G,B,A pixels land in guest memory as A8R8G8B8");

    /* Pitch 0 is one unbroken run, as libgcm sends an NV0039 copy of whole rows:
     * three rows from row 2 on, then four pixels of row 7. */
    memset(vm_base + GUEST_LOCAL_EA + 0x40000u, 0, 8u * 1024u);
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, 0x40000u + 2u * 1024u, 0u, 3u * 256u, 1u);
    const u8* run = vm_base + GUEST_LOCAL_EA + 0x40000u;
    CHECK(run[2u * 1024u - 1u] == 0 && run[2u * 1024u] == 0x44 && run[5u * 1024u - 1u] == 0x33 && run[5u * 1024u] == 0,
          "an unbroken run reads back exactly its rows");
    memset(&g_written, 0, sizeof g_written);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x40000u + 2u * 1024u, 0u, 3u * 256u, 1u);
    CHECK(g_written.n == 1 && g_written.surface == surface && g_written.x == 0 && g_written.y == 2 &&
          g_written.w == 256 && g_written.h == 3, "and is pushed as rows (%u,%u %ux%u)",
          g_written.x, g_written.y, g_written.w, g_written.h);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x40000u + 7u * 1024u + 16u, 0u, 4u, 1u);
    CHECK(g_written.n == 2 && g_written.x == 4 && g_written.y == 7 && g_written.w == 4 && g_written.h == 1,
          "a run shorter than a row is part of one (%u,%u %ux%u)",
          g_written.x, g_written.y, g_written.w, g_written.h);

    /* A texture whose bytes a transfer moved within the frame is read again on
     * its next use, not on the next frame. */
    const u32 tex = 0x000C0000u;
    memset(vm_base + GUEST_LOCAL_EA + tex, 0x11, 64);
    bind_texture_unit(RSX_LOCATION_LOCAL, tex);
    draw_triangle();
    const int uploads = stub.n_texture_upload;
    memset(vm_base + GUEST_LOCAL_EA + tex, 0x22, 64);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, tex, 0u, 16u, 1u);
    draw_triangle();
    CHECK(stub.n_texture_upload == uploads + 1 && g_upload_first[0] == 0x22,
          "a texture a transfer wrote is uploaded again in the same frame (%d -> %d)", uploads, stub.n_texture_upload);
    engine_down();
}

/* A tile bound over main memory: the RSX's reads and writes of it go through the tiling, the guest's bytes lie
 * where the tiling puts them. A retail title downsamples its scene into such a region with NV3089 for an SPU
 * depth-of-field job and samples the job's output; read linearly it showed as bands over the scene. */
#define TILE_OFF 0x00200000u
static void test_tiled_main_memory(void)
{
    printf("-- tiled main memory\n");
    const rsx_tile tile = { TILE_OFF, 0x80000u, 1024u, 2u };
    memset(vm_base + TILE_OFF, 0, tile.size);
    engine_up();
    rsx_tiling_set(0, RSX_LOCATION_MAIN, tile.offset, tile.size, tile.pitch, tile.bank);
    rsx_tiling_set(1, RSX_LOCATION_LOCAL, 0x40000u, 0x80000u, 1024u, 0u);   /* local: transparent */
    m(M_CONTEXT_DMA_COLOR_A, DMA_MAIN);
    m(M_COLOR_A_OFFSET, TILE_OFF);
    m(M_COLOR_A_PITCH, 1024u);
    draw_triangle();
    const u32 surface = stub.bound_rt[0];

    /* A surface stored to guest memory lands where the tiling puts each byte. */
    g_stub_ramp = 1;
    const u32 row5 = TILE_OFF + 5u * 1024u;
    rsx_draw_engine_guest_read(RSX_LOCATION_MAIN, row5, 1024u, 16u, 1u);
    g_stub_ramp = 0;
    int placed = 1, moved = 0;
    for (u32 c = 0; c < 16u; c++) {
        const u8* p = vm_base + rsx_tile_address(&tile, row5 + c * 4u);
        placed &= p[0] == 0x80 && p[1] == (u8)(4u * c + 1u) && p[2] == (u8)(4u * c + 2u) && p[3] == (u8)(4u * c + 3u);
        moved |= rsx_tile_address(&tile, row5 + c * 4u) != row5 + c * 4u;
    }
    CHECK(placed && moved, "a stored row lands at its tiled addresses (%s)", moved ? "they differ from the linear ones" : "same");

    /* Guest bytes pushed into the surface are read through the tiling. */
    const u32 px = TILE_OFF + 3u * 1024u + 2u * 4u;
    u8* t = vm_base + rsx_tile_address(&tile, px);
    t[0] = 0x80; t[1] = 0x01; t[2] = 0x02; t[3] = 0x03;
    memset(&g_written, 0, sizeof g_written);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_MAIN, px, 1024u, 5u, 4u);
    CHECK(g_written.n == 1 && g_written.surface == surface &&
          g_written.first[0] == 0x01 && g_written.first[1] == 0x02 && g_written.first[2] == 0x03 &&
          g_written.first[3] == 0x80, "a transfer into it pushes the pixel from its tiled address");

    /* A texture in the tile decodes the tiled bytes. */
    const u32 tex = TILE_OFF + 0x40000u;           /* past the 256x256 target */
    for (u32 c = 0; c < 4u; c++) {
        u8* q = vm_base + rsx_tile_address(&tile, tex + c * 4u);
        q[0] = 0xF0; q[1] = (u8)(0x10u + c); q[2] = (u8)(0x20u + c); q[3] = (u8)(0x30u + c);
    }
    bind_texture_unit(RSX_LOCATION_MAIN, tex);
    draw_triangle();
    CHECK(g_upload_first[0] == 0x10 && g_upload_first[3] == 0xF0 && g_upload_first[12] == 0x13 &&
          g_upload_first[14] == 0x33, "a texture in the tile reads its texels through the tiling");

    /* Unbound, the memory is linear again. */
    rsx_tiling_set(0, 0, 0, 0, 0, 0);
    memset(vm_base + row5, 0, 64);
    rsx_draw_engine_guest_read(RSX_LOCATION_MAIN, row5, 1024u, 16u, 1u);
    CHECK(vm_base[row5] == 0x44 && vm_base[row5 + 63] == 0x33, "an unbound tile is stored linearly");
    rsx_tiling_set(1, 0, 0, 0, 0, 0);
    engine_down();
}

/* Vertex, index and fragment program fetches out of a tile bound over main memory read through the tiling too:
 * every RSX client sees the region that way. Each byte is put only at its tiled address. */
static void tile_put_be(u8* p, u32 v, u32 bytes)
{
    for (u32 i = 0; i < bytes; i++) p[i] = (u8)(v >> (8u * (bytes - 1u - i)));
}
static char g_tiled_ps[65536];
static u32 tiled_fp_pipeline(void* u, const char* vs, const char* ps, const rsx_be_render_state* rs,
                             const rsx_vertex_layout_plan* layout, u32 stride, rsx_be_format rt, u32 rt_count)
{
    snprintf(g_tiled_ps, sizeof g_tiled_ps, "%s", ps ? ps : "");
    return stub_pipeline_create(u, vs, ps, rs, layout, stride, rt, rt_count);
}
static void test_tiled_fetches(void)
{
    printf("-- vertex, index and program fetches from tiled main memory\n");
    const rsx_tile tile = { TILE_OFF, 0x80000u, 1024u, 2u };
    const u32 vtx = TILE_OFF + 0x1000u, idx = TILE_OFF + 0x3000u + 8u, fp = TILE_OFF + 0x5000u;
    memset(vm_base + TILE_OFF, 0, tile.size);
    for (u32 i = 0; i < 8; i++) {
        const float f[4] = { (float)i, 0.0f, 0.0f, 1.0f };
        for (u32 c = 0; c < 4; c++) {
            u32 w; memcpy(&w, &f[c], 4);
            tile_put_be(vm_base + rsx_tile_address(&tile, vtx + i * 16u + c * 4u), w, 4);
        }
    }
    static const u32 tris[] = { 3, 1, 2, 7, 0, 5 };
    for (u32 i = 0; i < 6; i++) tile_put_be(vm_base + rsx_tile_address(&tile, idx + i * 2u), tris[i], 2);
    engine_up();
    rsx_tiling_set(0, RSX_LOCATION_MAIN, tile.offset, tile.size, tile.pitch, tile.bank);
    m(M_VTXBUF_OFFSET, 0x80000000u | vtx);
    m(0x181C, idx - 8u);                                   /* index array offset */
    m(0x1820, 1u | (1u << 4));                             /* main memory, 16-bit */
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    m(0x1824, 4u | (5u << 24));                            /* six indices past 8 bytes */
    m(M_BEGIN_END, 0u);
    u32 wrong = 0;
    const u32 drawn = stub.draw_indices ? stub.draw_indices : stub.draw_vertices;
    for (u32 k = 0; k < 6 && drawn == 6; k++) {
        float x;
        memcpy(&x, stub.captured_vertices[stub.draw_indices ? stub.captured_indices[k] : k], 4);
        wrong += x != (float)tris[k];
    }
    CHECK(stub.n_draw == 1 && drawn == 6 && !wrong,
          "an indexed draw reads its indices and vertices through the tiling (%u indices, %u vertices)",
          stub.draw_indices, stub.draw_vertices);

    rsx_draw_backend be = g_stub_backend;
    be.pipeline_create = tiled_fp_pipeline;
    rsx_draw_engine_set_backend(&be);
    u8 vp[16];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 1);
    m(0x1E9C, 0);                                          /* TRANSFORM_PROGRAM_LOAD */
    for (u32 i = 0; i < 4; i++) { u32 w; memcpy(&w, vp + i * 4, 4); m(0xB80 + i * 4, w); }
    m(0x1EA0, 0);                                          /* TRANSFORM_PROGRAM_START */
    /* One 16-byte instruction (half of a 32-byte block, which the tiling keeps whole) reading COL1 at its tiled
     * address; read linearly the program would be the one reading COL0 instead. */
    rsx_test_fp_instr(vm_base + rsx_tile_address(&tile, fp),
                      RSX_TEST_FP_OPC(RSX_TEST_FP_OP_MOV) | RSX_TEST_FP_MASK_XYZW |
                      RSX_TEST_FP_INSRC(2) | RSX_TEST_FP_END,
                      RSX_TEST_FP_SRC_INPUT | RSX_TEST_FP_SWZ_IDENT);
    rsx_test_fp_instr(vm_base + fp,
                      RSX_TEST_FP_OPC(RSX_TEST_FP_OP_MOV) | RSX_TEST_FP_MASK_XYZW |
                      RSX_TEST_FP_INSRC(1) | RSX_TEST_FP_END,
                      RSX_TEST_FP_SRC_INPUT | RSX_TEST_FP_SWZ_IDENT);
    m(0x08E4, fp | 2u);                                    /* SHADER_PROGRAM, main */
    m(0x1D60, 0x40u);                                      /* SHADER_CONTROL: fp32 exports */
    g_tiled_ps[0] = 0;
    draw_triangle();
    CHECK(stub.n_draw == 2 && strstr(g_tiled_ps, "input.col1") && !strstr(g_tiled_ps, "input.col0)"),
          "a fragment program in the tile is read through the tiling");
    m(0x08E4, 0);
    rsx_tiling_set(0, 0, 0, 0, 0, 0);
    engine_down();
}

/* Whole rows, every pixel different, both ways: a byte swapped between two
 * pixels, or a row converted only in part, shows up here. */
static void test_transfer_rows(void)
{
    printf("-- transfer rows\n");
    engine_up();
    m(M_COLOR_A_PITCH, 1024u);
    draw_triangle();

    /* Guest A,R,G,B -> surface R,G,B,A, 13 pixels (not a multiple of a vector). */
    u8* px = vm_base + GUEST_LOCAL_EA + 0x40000u + 5u * 1024u;
    for (u32 c = 0; c < 13; c++) {
        px[4 * c + 0] = (u8)(0xA0 + c); px[4 * c + 1] = (u8)(4 * c + 1);
        px[4 * c + 2] = (u8)(4 * c + 2); px[4 * c + 3] = (u8)(4 * c + 3);
    }
    memset(&g_written, 0, sizeof g_written);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x40000u + 5u * 1024u, 1024u, 13u, 2u);
    int ok = g_written.n == 1 && g_written.w == 13;
    for (u32 c = 0; ok && c < 13; c++)
        ok = g_written.row[4 * c + 0] == 4 * c + 1 && g_written.row[4 * c + 1] == 4 * c + 2 &&
             g_written.row[4 * c + 2] == 4 * c + 3 && g_written.row[4 * c + 3] == 0xA0 + c;
    CHECK(ok, "13 distinct A8R8G8B8 pixels arrive as R,G,B,A in order");

    /* Surface R,G,B,A -> guest A,R,G,B, 3 rows of 13 pixels, and nothing past them. */
    u8* rd = vm_base + GUEST_LOCAL_EA + 0x40000u + 8u * 1024u;
    for (u32 r = 0; r < 4; r++) memset(rd + r * 1024u, 0xEE, 14 * 4);
    g_stub_ramp = 1;
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, 0x40000u + 8u * 1024u, 1024u, 13u, 3u);
    g_stub_ramp = 0;
    ok = 1;
    for (u32 r = 0; ok && r < 3; r++)
        for (u32 c = 0; ok && c < 13; c++) {
            const u8* p = rd + r * 1024u + 4 * c;
            ok = p[0] == 0x80 + r && p[1] == 4 * c + 1 && p[2] == 4 * c + 2 && p[3] == 4 * c + 3;
        }
    CHECK(ok, "3 rows of 13 distinct R,G,B,A pixels land as A8R8G8B8 in order");
    CHECK(rd[13 * 4] == 0xEE && rd[3 * 1024u] == 0xEE,
          "the pixel after each row and the row after the rectangle are untouched");
    engine_down();
}

/* An HDR pass renders into an FP16 RGBA target, and the title copies it out
 * with a 2D transfer that counts 32-bit pixels: Twisted Metal's bloom and
 * flames reach its SPU post-FX that way. The copy has to get the GPU's
 * pixels, as big-endian halves, and only the bytes it names. */
static void test_transfer_reads_fp16(void)
{
    printf("-- transfer reads an FP16 surface\n");
    engine_up();
    m(M_SURFACE_FORMAT, 0xBu);                 /* F_W16Z16Y16X16 */
    m(M_COLOR_A_PITCH, 2048u);                 /* 256 pixels of 8 bytes */
    draw_triangle();

    const u32 row = 0x40000u + 3u * 2048u;
    u8* rd = vm_base + GUEST_LOCAL_EA + row;
    static const u8 px[8] = { 0x3C, 0x00, 0x40, 0x00, 0x42, 0x00, 0x44, 0x00 };

    /* Four 32-bit pixels from surface pixel 2: two FP16 pixels. */
    memset(rd, 0xEE, 64);
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, row + 2u * 8u, 2048u, 4u, 1u);
    CHECK(memcmp(rd + 16, px, 8) == 0 && memcmp(rd + 24, px, 8) == 0,
          "two FP16 pixels land as big-endian R,G,B,A halves (%02X %02X %02X %02X)",
          rd[16], rd[17], rd[18], rd[19]);
    CHECK(rd[15] == 0xEE && rd[32] == 0xEE, "and nothing around them is written");

    /* One 32-bit pixel starting half way into a surface pixel: its B,A. */
    memset(rd, 0xEE, 64);
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, row + 5u * 8u + 4u, 2048u, 1u, 1u);
    CHECK(memcmp(rd + 44, px + 4, 4) == 0 && rd[43] == 0xEE && rd[48] == 0xEE,
          "a transfer starting mid-pixel gets exactly the bytes it names");

    /* The last pixel of the row, asked for past the surface's width. */
    memset(rd + 2040, 0xEE, 8);
    rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL, row + 255u * 8u, 2048u, 8u, 1u);
    CHECK(memcmp(rd + 2040, px, 8) == 0, "a transfer past the width stops at the surface's edge");

    /* Bytes copied INTO an FP16 target are not pushed as A8R8G8B8 rows. */
    memset(&g_written, 0, sizeof g_written);
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, row, 2048u, 4u, 1u);
    CHECK(g_written.n == 0, "a transfer into an FP16 surface does not write it as A8R8G8B8");
    engine_down();
}

/* A target in main memory is what the SPUs read once the RSX releases a label:
 * Starhawk's motion vectors, and its half-size depth as 32-bit floats. */
static void test_main_targets_reach_guest(void)
{
    printf("-- a main-memory target is stored when a label is released\n");
    static const u32 release[] = { 0x1D70u, 0x1D74u, 0x0050u, 0x006Cu, 0xEB00u, 0xEB04u };
    static const u8 argb[4] = { 0x44, 0x11, 0x22, 0x33 }, be32[4] = { 0x44, 0x33, 0x22, 0x11 };
    const u32 off = 0x00280000u;
    u8* at = vm_base + off;
    engine_up();
    m(M_CONTEXT_DMA_COLOR_A, DMA_MAIN);
    m(M_COLOR_A_OFFSET, off);
    m(M_COLOR_A_PITCH, 1024u);
    for (u32 i = 0; i < sizeof release / sizeof *release; i++) {
        memset(at, 0xEE, 1024u * 257u);
        draw_triangle();
        CHECK(at[0] == 0xEE, "a draw alone stores nothing");
        m(release[i], 1u);
        CHECK(!memcmp(at, argb, 4) && !memcmp(at + 255u * 1024u + 1020u, argb, 4) &&
              at[256u * 1024u] == 0xEE, "method 0x%04X stores all 256x256 pixels", release[i]);
    }
    memset(at, 0xEE, 1024u);
    m(0x1D74u, 2u);
    CHECK(at[0] == 0xEE, "nothing drawn since, nothing stored");

    /* Two draws, each in its own scissor: the rectangle round both. */
    memset(at, 0xEE, 1024u * 16u);
    m(0x08C0u, 16u | (4u << 16)); m(0x08C4u, 5u | (1u << 16));
    draw_triangle();
    m(0x08C0u, 20u | (4u << 16)); m(0x08C4u, 2u | (3u << 16));
    draw_triangle();
    m(0x1D70u, 3u);
    int in = 0, out = 0;
    for (u32 y = 0; y < 16u; y++)
        for (u32 x = 0; x < 256u; x++) {
            const u8* p = at + y * 1024u + x * 4u;
            if (x >= 16u && x < 24u && y >= 2u && y < 6u) in += !memcmp(p, argb, 4);
            else out += p[0] != 0xEE;
        }
    CHECK(in == 32 && !out, "only the drawn part is stored (%d of 32 inside, %d outside)", in, out);
    m(0x08C0u, 4096u << 16); m(0x08C4u, 4096u << 16);

    m(M_SURFACE_FORMAT, 0xDu);                 /* F_X32 */
    draw_triangle();
    m(0x1D74u, 4u);
    CHECK(!memcmp(at, be32, 4), "a 32-bit float target is stored big-endian (%02X %02X %02X %02X)",
          at[0], at[1], at[2], at[3]);
    engine_down();

    u8* local = vm_base + GUEST_LOCAL_EA + 0x40000u;
    engine_up();
    memset(local, 0xEE, 1024u);
    draw_triangle();
    m(0x1D74u, 5u);
    CHECK(local[0] == 0xEE, "a target in local memory is not read back for a label");
    engine_down();
}

/* ---- indexed draws: big-endian index runs, restart sentinels ------------ */

#define IDX_OFFSET 0x00030000u
static void put_be(u8* p, u32 v, u32 bytes)
{
    for (u32 i = 0; i < bytes; i++) p[i] = (u8)(v >> (8u * (bytes - 1u - i)));
}
/* The x of the draw's k-th vertex, through its index list when it has one
 * (a list of distinct vertices is drawn without). */
static float drawn_x(u32 k)
{
    float x;
    memcpy(&x, stub.captured_vertices[stub.draw_indices ? stub.captured_indices[k] : k], 4);
    return x;
}
static int triangles_are(const u32* want, u32 n)
{
    if ((stub.draw_indices ? stub.draw_indices : stub.draw_vertices) != n) return 0;
    for (u32 k = 0; k < n; k++) if (drawn_x(k) != (float)want[k]) return 0;
    return 1;
}
static void indexed_case(const u32* idx, u32 n, int u32_indices, int restart, u32 sentinel,
                         u32 prim, const u32* want, u32 nwant, const char* what)
{
    engine_up();
    u8 saved[8 * 16]; memcpy(saved, vm_base + VTX_OFFSET, sizeof saved);
    for (u32 i = 0; i < 8; i++) {
        const float f[4] = { (float)i, 0.0f, 0.0f, 1.0f };
        for (u32 c = 0; c < 4; c++) { u32 w; memcpy(&w, &f[c], 4); put_be(vm_base + VTX_OFFSET + i * 16 + c * 4, w, 4); }
    }
    const u32 esz = u32_indices ? 4u : 2u;
    for (u32 i = 0; i < n; i++) put_be(vm_base + IDX_OFFSET + 8 + i * esz, idx[i], esz);
    m(0x181C, IDX_OFFSET);                                 /* index array offset */
    m(0x1820, 1u | ((u32_indices ? 0u : 1u) << 4));       /* main memory, type */
    m(0x1DAC, restart ? 1u : 0u);
    m(0x1DB0, sentinel);
    m(M_BEGIN_END, prim);
    m(0x1824, (8u / esz) | ((n - 1u) << 24));             /* first index past 8 bytes */
    m(M_BEGIN_END, 0u);
    CHECK(stub.n_draw == 1 && triangles_are(want, nwant), "%s (%u indices, %u vertices drawn)", what, stub.draw_indices, stub.draw_vertices);
    memcpy(vm_base + VTX_OFFSET, saved, sizeof saved);
    memset(vm_base + IDX_OFFSET, 0, 64);
    m(0x1DAC, 0u);
    engine_down();
}
static void test_indexed_runs(void)
{
    printf("-- indexed runs\n");
    static const u32 strip[] = { 0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7 };
    static const u32 strip_tris[] = { 0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7 };
    indexed_case(strip, 9, 0, 1, 0xFFFF, RSX_PRIMITIVE_TRIANGLE_STRIP, strip_tris, 12,
                 "16-bit strip cut by its restart sentinel");
    static const u32 strip32[] = { 0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7 };
    indexed_case(strip32, 9, 1, 1, 0xFFFFFFFFu, RSX_PRIMITIVE_TRIANGLE_STRIP, strip_tris, 12,
                 "32-bit strip cut by its restart sentinel");
    static const u32 tris[] = { 3, 1, 2, 7, 0, 5 };
    indexed_case(tris, 6, 0, 0, 0xFFFF, RSX_PRIMITIVE_TRIANGLES, tris, 6,
                 "16-bit triangle list in index order");
    static const u32 tris32[] = { 0x0003, 0x0001, 0x0002, 0x0007, 0x0000, 0x0005 };
    indexed_case(tris32, 6, 1, 0, 0xFFFFFFFFu, RSX_PRIMITIVE_TRIANGLES, tris, 6,
                 "32-bit triangle list in index order");
    /* A 16-bit buffer ignores a sentinel that does not fit in 16 bits. */
    static const u32 big_sentinel_tris[] = { 3, 1, 2 };
    indexed_case(big_sentinel_tris, 3, 0, 1, 0x10002u, RSX_PRIMITIVE_TRIANGLES, big_sentinel_tris, 3,
                 "16-bit restart off when the sentinel is wider than 16 bits");
}

static unsigned custom_reads;
static const u8* custom_guest_read(void* user, u32 location, u32 offset, u32 bytes)
{
    CHECK(user == &custom_reads, "custom memory resolver receives its user data");
    ++custom_reads;
    u32 ea = location == 0 ? GUEST_LOCAL_EA + offset : offset;
    if ((u64)ea + bytes > GUEST_BYTES) return NULL;
    return vm_base + ea;
}

static void test_custom_guest_mapping(void)
{
    engine_up();
    rsx_draw_engine_set_guest_memory(custom_guest_read, &custom_reads);
    custom_reads = 0;
    draw_triangle();
    CHECK(custom_reads > 0, "draw resolves vertices through runner's memory map");
    unsigned calls = custom_reads;
    rsx_draw_engine_set_guest_memory(NULL, NULL);
    draw_triangle();
    CHECK(custom_reads == calls, "clearing resolver restores default mapping");
    engine_down();
}

/* ---- polygon offset ------------------------------------------------------ */

#define M_POLY_OFFSET_POINT  0x0A60
#define M_POLY_OFFSET_LINE   0x0A64
#define M_POLY_OFFSET_FILL   0x0A68
#define M_POLY_OFFSET_FACTOR 0x0A78
#define M_POLY_OFFSET_BIAS   0x0A7C

static u32 po_bits(float f) { u32 u; memcpy(&u, &f, 4); return u; }

/* The slope the backend was told before the last draw. */
static float po_slope = -99.0f;
static u32 po_calls;
static void stub_set_depth_slope(void* u, float slope) { (void)u; po_slope = slope; po_calls++; }

/* SET_POLY_OFFSET_FILL_ENABLE with SCALE_FACTOR and BIAS: the slope reaches the
 * backend before each draw, the bias the vertex program's depth translate in
 * steps of the zeta format, Z16 or Z24, so that it is the same at every depth.
 * Both are 0 while the offset is off. A title draws its shadow casters, decals
 * and projected shadows with an offset so they do not fight the depth they sit
 * on. */
static void test_polygon_offset(void)
{
    printf("-- polygon offset\n");
    engine_up();
    static rsx_draw_backend be;
    be = g_stub_backend;
    be.set_depth_slope = stub_set_depth_slope;
    rsx_draw_engine_set_backend(&be);
    po_calls = 0;

    draw_triangle();
    const float z0 = stub.vp_xf[6];
#define PO_BIAS() (stub.vp_xf[6] - z0)
    CHECK(stub.n_draw == 1, "the draw executed");
    CHECK(po_calls == 1 && po_slope == 0.0f,
          "no offset: the backend is told 0 (%u calls, slope %g)", po_calls, po_slope);

    m(M_POLY_OFFSET_FACTOR, po_bits(-1.0f));
    m(M_POLY_OFFSET_BIAS, po_bits(-256.0f));
    draw_triangle();
    CHECK(po_slope == 0.0f && PO_BIAS() == 0.0f,
          "factor and bias alone change nothing while FILL is off");

    m(M_POLY_OFFSET_FILL, 1u);
    draw_triangle();
    CHECK(po_slope == -1.0f && PO_BIAS() == -256.0f / 16777216.0f,
          "FILL on: -1, and -256 steps of a Z24S8 zeta (slope %g bias %g)", po_slope, PO_BIAS());

    m(M_SURFACE_FORMAT, 8u | (1u << 5));          /* A8R8G8B8, Z16 */
    m(M_POLY_OFFSET_FACTOR, po_bits(0.25f));
    m(M_POLY_OFFSET_BIAS, po_bits(128.0f));
    draw_triangle();
    CHECK(po_slope == 0.25f && PO_BIAS() == 128.0f / 65536.0f,
          "a Z16 zeta's steps are 2^-16 (slope %g bias %g)", po_slope, PO_BIAS());

    /* The enable for what the primitive rasterises as: LINE for lines. */
    m(M_POLY_OFFSET_FILL, 0u);
    m(M_POLY_OFFSET_LINE, 1u);
    draw_triangle();
    CHECK(po_slope == 0.0f && PO_BIAS() == 0.0f,
          "LINE alone does not offset a triangle (slope %g bias %g)", po_slope, PO_BIAS());
    m(M_BEGIN_END, RSX_PRIMITIVE_LINES);
    m(M_DRAW_ARRAYS, 0u | ((2u - 1u) << 24));
    m(M_BEGIN_END, 0u);
    CHECK(po_slope == 0.25f && PO_BIAS() == 128.0f / 65536.0f,
          "LINE offsets a line list (slope %g bias %g)", po_slope, PO_BIAS());
    m(M_POLY_OFFSET_LINE, 0u);

    /* A NaN is no offset, not a NaN depth. */
    m(M_POLY_OFFSET_FILL, 1u);
    m(M_POLY_OFFSET_FACTOR, 0x7FC00000u);
    draw_triangle();
    CHECK(po_slope == 0.0f && PO_BIAS() == 128.0f / 65536.0f, "a NaN factor reads 0 (slope %g)", po_slope);
    m(M_POLY_OFFSET_BIAS, 0x7FC00000u);
    draw_triangle();
    CHECK(PO_BIAS() == 0.0f, "a NaN bias reads 0 (bias %g)", PO_BIAS());

    m(M_POLY_OFFSET_FILL, 0u);
    draw_triangle();
    CHECK(po_slope == 0.0f && PO_BIAS() == 0.0f, "FILL off again: none");
#undef PO_BIAS
    engine_down();
}

/* NV4097_INLINE_ARRAY: the vertices arrive IN the pushbuffer.
 *
 * Nothing consumed method 0x1818 at all, so a title that builds geometry this
 * way (Guitar Hero III draws its whole 2D layer as inline QUADS) issued draws
 * that reached the backend with no vertices and were counted as empty groups.
 * The regression this guards is silent by construction -- the draw is simply
 * absent -- so the check is both that a draw happens AND that its vertices
 * came from the stream rather than from the still-bound vertex array. */
static u32 f32_bits(float f) { u32 u; memcpy(&u, &f, 4); return u; }

static void test_inline_array(void)
{
    engine_up();
    /* ATTR0 alone: float4, stride 16. The array at VTX_OFFSET holds 1.0f in
     * every component (see main), so reading the array instead of the stream
     * is a distinguishable wrong answer. */
    m(M_VTXFMT, 2u | (4u << 4) | (16u << 8));

    const int before = stub.n_draw;
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    for (u32 v = 0; v < 3; v++) {
        m(M_INLINE_ARRAY, f32_bits(10.0f + (float)v));  /* x: 10, 11, 12 */
        m(M_INLINE_ARRAY, f32_bits(20.0f));
        m(M_INLINE_ARRAY, f32_bits(30.0f));
        m(M_INLINE_ARRAY, f32_bits(1.0f));
    }
    m(M_BEGIN_END, 0u);

    CHECK(stub.n_draw == before + 1, "inline array issues a draw");
    CHECK(stub.draw_vertices == 3, "inline array draws 3 vertices (got %u)",
          stub.draw_vertices);
    CHECK(stub.draw_topology == RSX_TOPOLOGY_TRIANGLES,
          "inline array keeps the primitive type");
    CHECK(stub.draw_first_vertex[0] == 10.0f &&
          stub.draw_first_vertex[1] == 20.0f &&
          stub.draw_first_vertex[2] == 30.0f,
          "inline vertices come from the stream, not the vertex array "
          "(got %g,%g,%g)", stub.draw_first_vertex[0],
          stub.draw_first_vertex[1], stub.draw_first_vertex[2]);
    engine_down();
}

/* ---- 9. the depth clear value --------------------------------------------- */

#define ZETA_OFFSET  0x00100000u        /* local memory */

static void test_depth_clear_value(void)
{
    printf("-- depth clear value\n");
    engine_up();
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_ZETA_OFFSET, ZETA_OFFSET);

    /* Z16 (depth field 1): the clear value is a bare depth16, and 0xFFFF its
     * far plane. Read as Z24S8 it would clear to 255/16777215. */
    m(M_SURFACE_FORMAT, 8u | (1u << 5));
    m(M_ZSTENCIL_CLEAR, 0xFFFFu);
    m(M_CLEAR_BUFFERS, 0x01u);
    CHECK(stub.n_clear_ds == 1 && stub.last_clear_depth == 1.0f,
          "a Z16 zeta cleared with 0xFFFF clears to 1.0 (%g)", stub.last_clear_depth);

    /* Z24S8 (depth field 2): depth24 << 8 | stencil8. */
    m(M_SURFACE_FORMAT, 8u | (2u << 5));
    m(M_ZSTENCIL_CLEAR, 0xFFFFFF00u);
    m(M_CLEAR_BUFFERS, 0x01u);
    CHECK(stub.last_clear_depth == 1.0f,
          "a Z24S8 zeta cleared with 0xFFFFFF00 clears to 1.0 (%g)", stub.last_clear_depth);

    /* 0 is the near plane. It used to read as 1.0, standing in for the
     * reset a flip does (the FIFO walker's job now). */
    m(M_ZSTENCIL_CLEAR, 0u);
    m(M_CLEAR_BUFFERS, 0x01u);
    CHECK(stub.last_clear_depth == 0.0f,
          "a zeta cleared with 0 clears to 0.0 (%g)", stub.last_clear_depth);
    engine_down();
}

/* ---- 9b. antialiased surfaces at sample resolution ------------------------ */

#define M_VIEWPORT_TRANSLATE  0x0A20
#define M_VIEWPORT_SCALE      0x0A30

static void mf(u32 method, float f) { u32 w; memcpy(&w, &f, 4); m(method, w); }

/* An antialiased surface holds its sample grid in memory (SURFACE_FORMAT
 * bits 12-15: 3 = 2x1, 4 and 5 = 2x2), so a texture reading it sees that
 * size. The surface is created at sample resolution; the viewport and
 * scissor registers stay in guest pixels and are scaled to match. */
static void test_antialiased_surface(void)
{
    printf("-- antialiased surface\n");
    static const struct { u32 aa, w, h, sx, sy; } cases[] = {
        { 0, 128,  64, 1, 1 },     /* CENTER_1 */
        { 3, 256,  64, 2, 1 },     /* DIAGONAL_CENTERED_2 */
        { 4, 256, 128, 2, 2 },     /* SQUARE_CENTERED_4 */
        { 5, 256, 128, 2, 2 },     /* SQUARE_ROTATED_4 */
    };
    for (u32 i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        engine_up();
        m(M_SURFACE_FORMAT, 8u | (cases[i].aa << 12));
        m(M_SURFACE_CLIP_H, 128u << 16);
        m(M_SURFACE_CLIP_V, 64u << 16);
        m(M_COLOR_A_OFFSET, 0x80000u);
        m(M_SCISSOR_H, 8u | (32u << 16));
        m(M_SCISSOR_V, 4u | (16u << 16));
        /* The whole 128x64-pixel viewport. */
        mf(M_VIEWPORT_TRANSLATE + 0, 64.0f); mf(M_VIEWPORT_TRANSLATE + 4, 32.0f);
        mf(M_VIEWPORT_SCALE + 0, 64.0f);     mf(M_VIEWPORT_SCALE + 4, -32.0f);
        draw_triangle();
        CHECK(stub.color_w == cases[i].w && stub.color_h == cases[i].h,
              "antialias %u: a 128x64 surface is created at %ux%u (got %ux%u)",
              cases[i].aa, cases[i].w, cases[i].h, stub.color_w, stub.color_h);
        CHECK(stub.scissor[0] == 8u * cases[i].sx && stub.scissor[1] == 4u * cases[i].sy &&
              stub.scissor[2] == 32u * cases[i].sx && stub.scissor[3] == 16u * cases[i].sy,
              "antialias %u: scissor 8,4 32x16 covers %u,%u %ux%u samples (got %u,%u %ux%u)",
              cases[i].aa, 8u * cases[i].sx, 4u * cases[i].sy, 32u * cases[i].sx,
              16u * cases[i].sy, stub.scissor[0], stub.scissor[1], stub.scissor[2],
              stub.scissor[3]);
        CHECK(stub.vp_xf[0] == 1.0f && stub.vp_xf[1] == 1.0f &&
              stub.vp_xf[4] == 0.0f && stub.vp_xf[5] == 0.0f,
              "antialias %u: the full-pixel viewport still maps to the whole surface "
              "(scale %g,%g offset %g,%g)", cases[i].aa, stub.vp_xf[0], stub.vp_xf[1],
              stub.vp_xf[4], stub.vp_xf[5]);
        engine_down();
    }
}

/* A smaller clip reuses the surface only on the same sample grid. An
 * antialiased target is stored at sample resolution, so the same memory
 * declared without antialiasing must not draw into the left part of it. */
static void test_surface_reuse_antialias(void)
{
    printf("-- surface reuse across antialias modes\n");
    engine_up();
    m(M_COLOR_A_PITCH, 2048u);
    m(M_SURFACE_FORMAT, 8u | (3u << 12));      /* DIAGONAL_CENTERED_2 */
    m(M_SURFACE_CLIP_H, 128u << 16);
    m(M_SURFACE_CLIP_V, 64u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 1 && stub.color_w == 256 && stub.color_h == 64,
          "the antialiased 128x64 target is created at 256x64 (%d, %ux%u)",
          stub.n_color_create, stub.color_w, stub.color_h);

    m(M_SURFACE_CLIP_H, 64u << 16);
    m(M_SURFACE_CLIP_V, 32u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 1,
          "a smaller clip on the same grid reuses the target (%d)", stub.n_color_create);

    m(M_SURFACE_FORMAT, 8u);                   /* CENTER_1 */
    m(M_SURFACE_CLIP_H, 128u << 16);
    m(M_SURFACE_CLIP_V, 64u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_color_create == 2 && stub.color_w == 128 && stub.color_h == 64,
          "the same memory without antialiasing is a 128x64 target (%d, %ux%u)",
          stub.n_color_create, stub.color_w, stub.color_h);
    engine_down();
}

/* A guest program pair whose fragment program reads WPOS (MOV r0, WPOS), on
 * targets of each sample grid: WPOS must count pixels, not the samples the
 * target is held at. */
#define WPOS_FP_OFFSET 0x00030000u       /* main memory */
static char g_wpos_ps[65536];
static u32 wpos_capture_pipeline(void* u, const char* vs, const char* ps,
                                 const rsx_be_render_state* rs,
                                 const rsx_vertex_layout_plan* layout,
                                 u32 stride, rsx_be_format rt, u32 rt_count)
{
    snprintf(g_wpos_ps, sizeof g_wpos_ps, "%s", ps ? ps : "");
    return stub_pipeline_create(u, vs, ps, rs, layout, stride, rt, rt_count);
}

static void test_antialiased_wpos(void)
{
    printf("-- WPOS on an antialiased surface\n");
    static const struct { u32 aa; const char* line; } cases[] = {
        { 0, NULL },
        { 3, "    input.position.xy = floor(input.position.xy / float2(2, 1)) + 0.5;\n" },
        { 4, "    input.position.xy = floor(input.position.xy / float2(2, 2)) + 0.5;\n" },
        { 5, "    input.position.xy = floor(input.position.xy / float2(2, 2)) + 0.5;\n" },
    };
    engine_up();
    rsx_draw_backend be = g_stub_backend;
    be.pipeline_create = wpos_capture_pipeline;
    rsx_draw_engine_set_backend(&be);
    u8 vp[16];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 1);
    m(0x1E9C, 0);                                    /* TRANSFORM_PROGRAM_LOAD */
    for (u32 i = 0; i < 4; i++) { u32 w; memcpy(&w, vp + i * 4, 4); m(0xB80 + i * 4, w); }
    m(0x1EA0, 0);                                    /* TRANSFORM_PROGRAM_START */
    rsx_test_fp_instr(vm_base + WPOS_FP_OFFSET,
                      RSX_TEST_FP_OPC(RSX_TEST_FP_OP_MOV) | RSX_TEST_FP_MASK_XYZW |
                      RSX_TEST_FP_INSRC(0) | RSX_TEST_FP_END,
                      RSX_TEST_FP_SRC_INPUT | RSX_TEST_FP_SWZ_IDENT);
    m(0x08E4, WPOS_FP_OFFSET | 2u);                  /* SHADER_PROGRAM, main */
    m(0x1D60, 0x40u);                                /* SHADER_CONTROL: fp32 exports */
    u32 handles[4];
    for (u32 i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        m(M_SURFACE_FORMAT, 8u | (cases[i].aa << 12));
        const int before = stub.n_pipeline_create;
        draw_triangle();
        handles[i] = stub.bound_pipeline;
        /* SQUARE_ROTATED_4 has SQUARE_CENTERED_4's 2x2 grid, and its pipeline. */
        const int built = cases[i].aa == 5 ? 0 : 1;
        CHECK(stub.n_pipeline_create == before + built && stub.n_draw &&
              strstr(g_wpos_ps, "_rsx_wpos(input.position)"),
              "antialias %u: the WPOS program draws (%d new pipeline)", cases[i].aa, built);
        if (cases[i].line)
            CHECK(strstr(g_wpos_ps, cases[i].line) != NULL,
                  "antialias %u: WPOS is the centre of the pixel, not of the sample", cases[i].aa);
        else
            CHECK(strstr(g_wpos_ps, "input.position.xy =") == NULL,
                  "antialias 0: WPOS is the host position as before");
    }
    CHECK(handles[0] != handles[1] && handles[1] != handles[2] && handles[2] == handles[3],
          "the sample grid is part of the pipeline key");
    m(M_SURFACE_FORMAT, 8u | (3u << 12));
    const int before = stub.n_pipeline_create;
    draw_triangle();
    CHECK(stub.n_pipeline_create == before && stub.bound_pipeline == handles[1],
          "back on the 2x1 grid, its pipeline is reused");
    m(0x08E4, 0);

    engine_down();
}

/* ---- 10. a zeta or a target read in a texture format of its own --------- */

static void test_depth_read_as_color(void)
{
    printf("-- zeta read as A8R8G8B8\n");
    engine_up();
    /* A depth-only pass, with colour A named at the zeta's own address and
     * nothing written to it: how a title points an unused colour target. */
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_SURFACE_FORMAT, 8u | (2u << 5));
    m(M_ZETA_OFFSET, ZETA_OFFSET);
    m(M_ZETA_PITCH, 256u * 4u);
    m(M_COLOR_A_OFFSET, ZETA_OFFSET);
    m(M_COLOR_MASK, 0u);
    m(M_DEPTH_TEST, 1u);
    m(M_DEPTH_WRITE, 1u);
    draw_triangle();
    CHECK(stub.n_draw == 1, "the depth-only pass drew");

    /* The next pass reads that address as A8R8G8B8, the zeta still bound:
     * the bytes are the zeta's, stored to guest memory from the depth
     * target, not the untouched colour target's. */
    m(M_COLOR_MASK, 0x01010101u);
    m(M_DEPTH_TEST, 0u);
    m(M_DEPTH_WRITE, 0u);
    m(M_COLOR_A_OFFSET, 0x90000u);
    bind_texture_unit(RSX_LOCATION_LOCAL, ZETA_OFFSET);
    const int uploads = stub.n_texture_create;
    draw_triangle();
    const u8* z = vm_base + GUEST_LOCAL_EA + ZETA_OFFSET;
    CHECK(stub.n_depth_readback == 1, "the depth target was read back (%d)",
          stub.n_depth_readback);
    CHECK(z[0] == 0x80 && z[1] == 0x00 && z[2] == 0x00 && z[3] == 0x00,
          "guest memory holds depth 0.5 laid out as Z24S8 (%02X %02X %02X %02X)",
          z[0], z[1], z[2], z[3]);
    CHECK(stub.n_texture_create == uploads + 1 &&
          stub.bound_tex[0] == stub.last_created_texture,
          "the unit samples a texture decoded from those bytes");

    /* No depth write since: nothing is read back again. */
    draw_triangle();
    CHECK(stub.n_depth_readback == 1,
          "an unchanged depth target is not read back again (%d)", stub.n_depth_readback);
    engine_down();
}

/* A DEPTH24_D8 texture over a written depth target samples the backend's
 * snapshot of it. A clear invalidates that snapshot and the next read takes a
 * new one; the old one has to be released, or a shadow map cleared and read
 * every frame leaks a backend texture a frame. */
static void depth_pass(void)
{
    m(M_ZETA_OFFSET, ZETA_OFFSET);
    m(M_COLOR_MASK, 0u);
    m(M_DEPTH_TEST, 1u);
    m(M_DEPTH_WRITE, 1u);
    m(M_CLEAR_BUFFERS, 0x01u);
    draw_triangle();
}

static u32 sample_depth(void)
{
    m(M_ZETA_OFFSET, 0x00200000u);            /* another zeta: not the one read */
    m(M_COLOR_MASK, 0x01010101u);
    m(M_DEPTH_TEST, 0u);
    m(M_DEPTH_WRITE, 0u);
    bind_texture_unit(RSX_LOCATION_LOCAL, ZETA_OFFSET);
    m(M_TEX_UNIT + 0x04, 1u | (2u << 4) | ((0x90u | 0x20u) << 8) | (1u << 16));
    draw_triangle();
    return stub.bound_tex[0];
}

static void test_depth_snapshot_release(void)
{
    printf("-- depth snapshot release\n");
    engine_up();
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_SURFACE_FORMAT, 8u | (2u << 5));
    m(M_ZETA_PITCH, 256u * 4u);
    m(M_COLOR_A_OFFSET, 0x90000u);

    depth_pass();
    const u32 first = sample_depth();
    CHECK(stub.n_depth_snapshot == 1 && first && stub.alive[first],
          "the first read samples a snapshot (%d, handle %u)", stub.n_depth_snapshot, first);
    CHECK(sample_depth() == first && stub.n_depth_snapshot == 1,
          "an unchanged depth target keeps its snapshot");

    depth_pass();
    const u32 second = sample_depth();
    CHECK(stub.n_depth_snapshot == 2 && second && second != first,
          "after a clear and a new depth pass the read takes a new snapshot (%d)",
          stub.n_depth_snapshot);
    CHECK(!stub.alive[first], "the stale snapshot was released");
    CHECK(stub.alive[second], "the current one is alive");

    /* A clip bigger than the canvas recreates the depth target; its
     * snapshot goes too. */
    m(M_SURFACE_CLIP_H, 2048u << 16);
    m(M_SURFACE_CLIP_V, 1024u << 16);
    m(M_ZETA_OFFSET, ZETA_OFFSET);
    m(M_DEPTH_TEST, 1u);
    m(M_DEPTH_WRITE, 1u);
    draw_triangle();
    CHECK(stub.n_depth_create >= 3 && !stub.alive[second],
          "a recreated depth target releases its old snapshot (%d depth targets)",
          stub.n_depth_create);
    CHECK(stub.n_released[second] == 1,
          "and releases it once (%d calls)", stub.n_released[second]);
    engine_down();
}

/* The same clear, depth pass and read, against a backend that refills one
 * texture per depth target in place: the handle it returns again is the one
 * the engine already holds, and it has to stay alive for the draw that
 * samples it. Releasing the previous snapshot without comparing handles
 * releases the one just returned, so every second pass samples a released
 * texture and the next request makes a new one. */
static void test_depth_snapshot_refilled_in_place(void)
{
    printf("-- depth snapshot refilled in place stays alive\n");
    engine_up();
    g_snapshot_in_place = 1; g_snapshot_kept = 0;
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_SURFACE_FORMAT, 8u | (2u << 5));
    m(M_ZETA_PITCH, 256u * 4u);
    m(M_COLOR_A_OFFSET, 0x90000u);

    int taken = 0, dead = 0;
    u32 first = 0;
    for (int pass = 0; pass < 4; pass++) {
        depth_pass();
        const int before = stub.n_depth_snapshot;
        const u32 snap = sample_depth();
        if (stub.n_depth_snapshot != before + 1) continue;
        taken++;
        if (!first) first = snap;
        if (!snap || snap != g_snapshot_kept || !stub.alive[snap]) dead++;
    }
    CHECK(taken == 4, "each pass after a clear asks for a snapshot (%d of 4)", taken);
    CHECK(dead == 0, "every pass samples the live refilled snapshot (%d sampled a released one)",
          dead);
    CHECK(first && g_snapshot_kept == first && stub.n_released[first] == 0,
          "one texture serves every pass and is never released (%u, %u, %d release calls)",
          first, g_snapshot_kept, first ? stub.n_released[first] : -1);
    g_snapshot_in_place = 0; g_snapshot_kept = 0;
    engine_down();
}

/* depth_as_color: the zeta's bytes made on the GPU, no store to guest memory. */
static int g_argb_calls, g_argb_fail;
static u32 g_argb_w, g_argb_h, g_argb_fmt;
static u32 stub_depth_as_color(void* u, u32 d, u32 w, u32 h, u32 fmt)
{
    (void)u; (void)d;
    g_argb_calls++;
    g_argb_w = w; g_argb_h = h; g_argb_fmt = fmt;
    return g_argb_fail ? 0 : stub_handle();
}

/* A pass at ZETA_OFFSET (256 x 256) through a zeta of SURFACE_FORMAT depth
 * field `zfmt` (2 Z24S8, 1 Z16) at its natural pitch, then the zeta moved away
 * (or, with `keep_zeta`, left bound with depth writes off) and the unit set to
 * read it as a linear 4x4 texture of format `tex_fmt` and `pitch`. */
static void depth_pass_then_read_as(u32 zfmt, u32 tex_fmt, u32 pitch, int keep_zeta)
{
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_SURFACE_FORMAT, 8u | (zfmt << 5));
    m(M_ZETA_OFFSET, ZETA_OFFSET);
    m(M_ZETA_PITCH, 256u * (zfmt == 1u ? 2u : 4u));
    m(M_COLOR_MASK, 0u);
    m(M_DEPTH_TEST, 1u);
    m(M_DEPTH_WRITE, 1u);
    m(M_TEX_UNIT + 0x0C, 0u);                  /* the pass samples nothing */
    draw_triangle();
    if (!keep_zeta) m(M_ZETA_OFFSET, ZETA_OFFSET + 0x100000u);
    m(M_COLOR_MASK, 0x01010101u);
    m(M_DEPTH_TEST, 0u);
    m(M_DEPTH_WRITE, 0u);
    bind_texture_unit(RSX_LOCATION_LOCAL, ZETA_OFFSET);
    m(M_TEX_UNIT + 0x04, 1u | (2u << 4) | ((tex_fmt | 0x20u) << 8) | (1u << 16));
    m(0x1840 /* control3: pitch */, pitch);
}

static void depth_pass_then_read_ex(u32 pitch, int keep_zeta)
{
    depth_pass_then_read_as(2u, 0x85u, pitch, keep_zeta);
}

static void depth_pass_then_read(u32 pitch) { depth_pass_then_read_ex(pitch, 0); }

static void test_depth_read_as_argb_on_gpu(void)
{
    printf("-- zeta read as A8R8G8B8, converted by the backend\n");
    engine_up();
    rsx_draw_backend be = g_stub_backend;
    be.depth_as_color = stub_depth_as_color;
    rsx_draw_engine_set_backend(&be);
    g_argb_calls = 0; g_argb_fail = 0;
    u8* z = vm_base + GUEST_LOCAL_EA + ZETA_OFFSET;
    memset(z, 0x5A, 16);

    depth_pass_then_read(256u * 4u);
    const int uploads = stub.n_texture_create;
    draw_triangle();
    const u32 first = stub.bound_tex[0];
    CHECK(g_argb_calls == 1 && g_argb_w == 4 && g_argb_h == 4 && g_argb_fmt == 0x85u && first,
          "the backend made the 4x4 A8R8G8B8 texture (%d calls, %ux%u, fmt %02X)",
          g_argb_calls, g_argb_w, g_argb_h, g_argb_fmt);
    CHECK(stub.n_depth_readback == 0 && stub.n_texture_create == uploads && z[0] == 0x5A,
          "nothing was read back, stored or uploaded (%d readbacks)", stub.n_depth_readback);

    draw_triangle();
    CHECK(g_argb_calls == 1 && stub.bound_tex[0] == first,
          "no depth write since: the same texture (%d calls)", g_argb_calls);

    depth_pass_then_read(256u * 4u);
    draw_triangle();
    CHECK(g_argb_calls == 2 && stub.bound_tex[0] != first && !stub.alive[first],
          "a new depth write: a new texture, the old one released (%d calls)", g_argb_calls);

    /* Another pitch is not the zeta's layout: guest memory as before. */
    depth_pass_then_read(512u * 4u);
    draw_triangle();
    CHECK(g_argb_calls == 2 && stub.n_depth_readback == 1,
          "a texture of another pitch goes through guest memory (%d calls, %d readbacks)",
          g_argb_calls, stub.n_depth_readback);

    /* The zeta still bound, depth writes off: converted all the same, and
     * kept while no draw writes depth. */
    depth_pass_then_read_ex(256u * 4u, 1);
    draw_triangle();
    const u32 bound = stub.bound_tex[0];
    CHECK(g_argb_calls == 3 && stub.n_depth_readback == 1 && bound,
          "the bound zeta is converted too, not read back (%d calls, %d readbacks)",
          g_argb_calls, stub.n_depth_readback);
    draw_triangle();
    CHECK(g_argb_calls == 3 && stub.bound_tex[0] == bound,
          "and reused while no draw wrote depth (%d calls)", g_argb_calls);

    /* A backend that cannot: guest memory as before. */
    g_argb_fail = 1;
    depth_pass_then_read(256u * 4u);
    draw_triangle();
    CHECK(g_argb_calls == 4 && stub.n_depth_readback == 2 &&
          stub.bound_tex[0] == stub.last_created_texture &&
          z[0] == 0x80 && z[1] == 0x00 && z[2] == 0x00 && z[3] == 0x00,
          "refused: depth 0.5 stored as Z24S8 and decoded (%d readbacks, %02X %02X %02X %02X)",
          stub.n_depth_readback, z[0], z[1], z[2], z[3]);
    engine_down();
}

static void test_z16_read_as_depth16_on_gpu(void)
{
    printf("-- Z16 zeta read as DEPTH16, converted by the backend\n");
    engine_up();
    rsx_draw_backend be = g_stub_backend;
    be.depth_as_color = stub_depth_as_color;
    rsx_draw_engine_set_backend(&be);
    g_argb_calls = 0; g_argb_fail = 0;
    u8* z = vm_base + GUEST_LOCAL_EA + ZETA_OFFSET;
    memset(z, 0x5A, 16);

    /* A shadow map: Z16 at pitch 512, read as DEPTH16 of that pitch. */
    depth_pass_then_read_as(1u, 0x92u, 256u * 2u, 0);
    const int uploads = stub.n_texture_create;
    draw_triangle();
    const u32 first = stub.bound_tex[0];
    CHECK(g_argb_calls == 1 && g_argb_fmt == 0x92u && g_argb_w == 4 && g_argb_h == 4 && first,
          "the backend made the 4x4 DEPTH16 texture (%d calls, fmt %02X)", g_argb_calls, g_argb_fmt);
    CHECK(stub.n_depth_readback == 0 && stub.n_texture_create == uploads && z[0] == 0x5A,
          "nothing was read back, stored or uploaded (%d readbacks)", stub.n_depth_readback);
    draw_triangle();
    CHECK(g_argb_calls == 1 && stub.bound_tex[0] == first,
          "no depth write since: the same texture (%d calls)", g_argb_calls);

    /* The other pairings are not what the hook makes: guest memory. */
    depth_pass_then_read_as(1u, 0x85u, 256u * 2u, 0);
    draw_triangle();
    depth_pass_then_read_as(2u, 0x92u, 256u * 4u, 0);
    draw_triangle();
    CHECK(g_argb_calls == 1 && stub.n_depth_readback == 2,
          "Z16 as A8R8G8B8 and Z24S8 as DEPTH16 go through guest memory (%d calls, %d readbacks)",
          g_argb_calls, stub.n_depth_readback);

    /* Refused: the store rounds d * 0xFFFF exactly, as the hook does. In
     * float, 0.501953125 * 65535 rounds up to the half and stores 0x8080. */
    g_argb_fail = 1;
    g_readback_depth = 0.501953125f;
    depth_pass_then_read_as(1u, 0x92u, 256u * 2u, 0);
    draw_triangle();
    CHECK(g_argb_calls == 2 && stub.n_depth_readback == 3 &&
          stub.bound_tex[0] == stub.last_created_texture && z[0] == 0x80 && z[1] == 0x7F,
          "refused: the depth stored as Z16 round(d * 0xFFFF) = 0x807F (%d readbacks, %02X %02X)",
          stub.n_depth_readback, z[0], z[1]);
    g_readback_depth = 0.5f;
    engine_down();
}

/* A depth-writing draw through a 256x256 Z24S8 zeta at `offset`; returns the
 * depth target it was given, or 0. */
static u32 depth_draw_at(u32 offset)
{
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_SURFACE_FORMAT, 8u | (2u << 5));
    m(M_ZETA_OFFSET, offset);
    m(M_ZETA_PITCH, 256u * 4u);
    m(M_COLOR_MASK, 0u);
    m(M_DEPTH_TEST, 1u);
    m(M_DEPTH_WRITE, 1u);
    m(M_TEX_UNIT + 0x0C, 0u);
    stub.bound_depth = 0;
    draw_triangle();
    return stub.bound_depth;
}

/* The zeta and surface tables used to keep every target forever: once 64
 * addresses had been rendered to, a new one got no slot, and a level loaded
 * after enough cutscenes rendered its shadow maps nowhere. A full table now
 * gives up the entry used longest ago, but never one used this frame or the
 * last, and a texture read counts as a use. */
static void test_full_tables_evict_the_oldest(void)
{
    printf("-- full surface and zeta tables evict the least recently used\n");
    engine_up();
#define ZETA_AT(k) (0x00100000u + (u32)(k) * 0x1000u)
    u32 h[64];
    for (u32 k = 0; k < 64; k++) h[k] = depth_draw_at(ZETA_AT(k));
    CHECK(h[0] && h[63], "64 zetas got depth targets");
    rsx_draw_engine_present();
    rsx_draw_engine_present();

    /* Zeta 1 is read as a texture this frame, through zeta 63. */
    m(M_COLOR_MASK, 0x01010101u);
    m(M_DEPTH_TEST, 0u);
    m(M_DEPTH_WRITE, 0u);
    bind_texture_unit(RSX_LOCATION_LOCAL, ZETA_AT(1));
    m(0x1840 /* control3: pitch */, 256u * 4u);
    draw_triangle();

    int creates = stub.n_depth_create;
    const u32 n64 = depth_draw_at(ZETA_AT(64));
    CHECK(n64 && stub.n_depth_create == creates + 1 && !stub.alive[h[0]],
          "a 65th zeta takes the oldest one's slot (%d creates, zeta 0 %s)",
          stub.n_depth_create - creates, stub.alive[h[0]] ? "alive" : "released");
    const u32 n65 = depth_draw_at(ZETA_AT(65));
    CHECK(n65 && stub.alive[h[1]] && !stub.alive[h[2]] && stub.alive[h[63]],
          "the next skips the zeta read this frame and the one bound (1 %d, 2 %d, 63 %d)",
          stub.alive[h[1]], stub.alive[h[2]], stub.alive[h[63]]);

    /* Zetas 3..62 are the only old ones left; after them nothing is evicted. */
    u32 made = 0;
    for (u32 k = 66; k < 66 + 61; k++) {
        creates = stub.n_depth_create;
        depth_draw_at(ZETA_AT(k));
        if (stub.n_depth_create == creates + 1) made++;
    }
    CHECK(made == 60 && stub.alive[h[1]] && stub.alive[h[63]] && stub.alive[n64],
          "60 more evict zetas 3..62, then a full table of this frame's zetas refuses (%u)", made);
#undef ZETA_AT

    /* Colour surfaces: the same rule, and the presented one stays. */
    const u32 base_color = stub.bound_rt[0];
    m(M_DEPTH_TEST, 0u);
    m(M_DEPTH_WRITE, 0u);
    m(M_COLOR_MASK, 0x01010101u);
    m(M_CONTEXT_DMA_ZETA, 0u);
    u32 c[64];
    for (u32 k = 0; k < 63; k++) {
        m(M_COLOR_A_OFFSET, 0x00200000u + k * 0x10000u);
        draw_triangle();
        c[k] = stub.bound_rt[0];
    }
    rsx_draw_engine_present();
    rsx_draw_engine_present();
    creates = stub.n_color_create;
    m(M_COLOR_A_OFFSET, 0x00200000u + 63u * 0x10000u);
    draw_triangle();
    CHECK(stub.n_color_create == creates + 1 && !stub.alive[base_color] &&
          stub.alive[c[62]] && stub.alive[c[0]],
          "a 65th surface takes the oldest one's slot, not the presented one's (%d creates)",
          stub.n_color_create - creates);
    engine_down();
}

static void test_color_read_as_float(void)
{
    printf("-- colour target read as X32_FLOAT\n");
    engine_up();
    m(M_COLOR_A_PITCH, 256u * 4u);
    m(M_CLEAR_BUFFERS, 0xF0u);                   /* a colour write at 0x40000 */
    const u32 surface = stub.last_created_color;

    /* Read back as X32_FLOAT, the target's 32-bit pixels are floats a pass
     * packed into it: they come from guest memory, where the target's pixels
     * are stored as A,R,G,B first. */
    m(M_COLOR_A_OFFSET, 0x90000u);
    bind_texture_unit(RSX_LOCATION_LOCAL, 0x40000u);
    m(M_TEX_UNIT + 0x04, 1u | (2u << 4) | ((0x9Cu | 0x20u) << 8) | (1u << 16));
    const int uploads = stub.n_texture_create;
    draw_triangle();
    const u8* p = vm_base + GUEST_LOCAL_EA + 0x40000u;
    CHECK(p[0] == 0x44 && p[1] == 0x11 && p[2] == 0x22 && p[3] == 0x33,
          "the target was stored to guest memory as A,R,G,B (%02X %02X %02X %02X)",
          p[0], p[1], p[2], p[3]);
    CHECK(stub.n_texture_create == uploads + 1 && stub.bound_tex[0] != surface,
          "the unit decodes those bytes instead of sampling the RGBA8 image");
    engine_down();
}

/* A cached texture over a colour target the engine stores to guest memory
 * again: the new bytes reach the texture at its next use, and once the
 * stores stop the cache settles instead of re-decoding every frame. */
static void test_engine_rewrite_reuploads(void)
{
    printf("-- texture over a re-stored colour target\n");
    engine_up();
    m(M_COLOR_A_PITCH, 256u * 4u);
    m(M_CLEAR_BUFFERS, 0xF0u);                   /* a colour write at 0x40000 */
    m(M_COLOR_A_OFFSET, 0x90000u);
    bind_texture_unit(RSX_LOCATION_LOCAL, 0x40000u);
    m(M_TEX_UNIT + 0x04, 1u | (2u << 4) | ((0x9Cu | 0x20u) << 8) | (1u << 16));
    draw_triangle();
    const int first = stub.n_texture_create;
    const u32 first_tex = stub.bound_tex[0];

    /* The target is written again with other pixels and stored once more. */
    rsx_draw_engine_present();
    const u8 saved[4] = { g_stub_pixel[0], g_stub_pixel[1], g_stub_pixel[2], g_stub_pixel[3] };
    g_stub_pixel[0] = 0x55;
    m(M_COLOR_A_OFFSET, 0x40000u);
    m(M_CLEAR_BUFFERS, 0xF0u);
    m(M_COLOR_A_OFFSET, 0x90000u);
    draw_triangle();
    const u8* p = vm_base + GUEST_LOCAL_EA + 0x40000u;
    CHECK(p[1] == 0x55, "the target was stored to guest memory again (%02X)", p[1]);
    CHECK(stub.n_texture_create == first + 1 && stub.alive[first_tex] == 0 &&
          stub.bound_tex[0] == stub.last_created_texture,
          "the texture over it is re-decoded from the new bytes (%d creates)",
          stub.n_texture_create - first);

    /* No more stores: at most one more decode, then none. */
    const int settled = stub.n_texture_create;
    for (int f = 0; f < 3; f++) { rsx_draw_engine_present(); draw_triangle(); }
    const int after = stub.n_texture_create;
    rsx_draw_engine_present();
    for (int f = 0; f < 12; f++) { rsx_draw_engine_present(); draw_triangle(); }
    CHECK(after - settled <= 1 && stub.n_texture_create == after,
          "unchanged bytes settle (%d then %d more decodes)",
          after - settled, stub.n_texture_create - after);
    memcpy(g_stub_pixel, saved, sizeof saved);
    engine_down();
}

/* The register-based fullscreen compositor has no array or inline stream.
 * Capture each position completion with the attributes current at that time. */
static void immediate_vertex(float x, float y, float u, float v)
{
    m(0x18C0, f32_bits(u)); m(0x18C4, f32_bits(v)); /* ATTR8 DATA2F */
    m(0x1500, f32_bits(x)); m(0x1504, f32_bits(y));
    m(0x1508, f32_bits(-1.0f));                    /* ATTR0 DATA3F */
}

static void test_immediate_compositor(void)
{
    engine_up();
    /* Leave array declarations pointing outside readable guest memory. */
    m(M_VTXBUF_OFFSET, 0xFFFFFFF0u);
    m(0x1738, 0x7FFFFFF0u); m(0x173C, 0x7FFFFFF0u);
    m(M_VTXFMT, 2u | (4u << 4) | (16u << 8) | (7u << 16));
    immediate_vertex(99, 98, 97, 96); /* constants outside BEGIN do not draw */
    m(M_BEGIN_END, 6u);              /* retail fullscreen TRIANGLE_STRIP */
    immediate_vertex(-1, -1, 0, 1);
    immediate_vertex(3, -1, 2, 1);
    immediate_vertex(-1, 3, 0, -1);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 1, "register fullscreen triangle issues a draw");
    CHECK(stub.draw_vertices == 3 && stub.draw_indices == 3,
          "register triangle uploads 3 vertices/indices, got %u/%u",
          stub.draw_vertices, stub.draw_indices);
    CHECK(stub.draw_topology == RSX_TOPOLOGY_TRIANGLES, "strip rebuilt as triangles");
    const float expected[3][4] = {{-1,-1,0,1}, {3,-1,2,1}, {-1,3,0,-1}};
    for (u32 i = 0; i < 3; i++) {
        CHECK(stub.captured_vertices[i][0] == expected[i][0] &&
              stub.captured_vertices[i][1] == expected[i][1] &&
              stub.captured_vertices[i][2] == -1 && stub.captured_vertices[i][3] == 1,
              "immediate position %u preserved independently of arrays", i);
        CHECK(stub.captured_vertices[i][32] == expected[i][2] &&
              stub.captured_vertices[i][33] == expected[i][3] &&
              stub.captured_vertices[i][34] == 0 && stub.captured_vertices[i][35] == 1,
              "immediate UV %u preserved at position completion", i);
        CHECK(stub.captured_indices[i] == i, "immediate strip index %u", i);
    }
    m(M_BEGIN_END, 8u);
    immediate_vertex(-1,-1,0,0); immediate_vertex(1,-1,1,0);
    immediate_vertex(1,1,1,1); immediate_vertex(-1,1,0,1);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 2 && stub.draw_vertices == 4 && stub.draw_indices == 6,
          "immediate quad rebuilt without previous group vertices");
    m(M_BEGIN_END, 6u);
    m(0x18C0, f32_bits(8)); m(0x18C4, f32_bits(9));
    m(0x1500, f32_bits(8)); m(0x1504, f32_bits(9)); /* incomplete position */
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 2, "UV and incomplete position do not emit a vertex");
    /* DATA4F completes on W and preserves an explicit W. */
    m(M_BEGIN_END, 5u);
    for (u32 i = 0; i < 3; i++) {
        m(0x1C00, f32_bits((float)i)); m(0x1C04, f32_bits(2));
        m(0x1C08, f32_bits(3)); m(0x1C0C, f32_bits(4));
    }
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 3 && stub.draw_vertices == 3 &&
          stub.captured_vertices[2][0] == 2 && stub.captured_vertices[2][3] == 4,
          "DATA4F position emits once at W with explicit W preserved");
    m(M_BEGIN_END, 5u);
    immediate_vertex(1,2,3,4);
    m(M_DRAW_ARRAYS, 2u << 24);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 3, "mixed immediate and arrays reject the entire group");
    m(M_BEGIN_END, 5u);
    for (u32 i = 0; i < 4098; i++) immediate_vertex(1,2,3,4);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 3, "oversized immediate group never draws a truncated prefix");
    m(M_BEGIN_END, 6u);
    immediate_vertex(-1,-1,0,1); immediate_vertex(3,-1,2,1);
    immediate_vertex(-1,3,0,-1);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 4 && stub.draw_vertices == 3,
          "BEGIN recovers after oversized or mixed groups");
    m(M_BEGIN_END, 5u);
    for (u32 attr = 0; attr < 16; attr++)
        for (u32 lane = 0; lane < 4; lane++) m(0x1C00 + attr * 16 + lane * 4, 0);
    /* The ATTR0 above emits the first vertex, then emit two more zero positions. */
    for (u32 v = 0; v < 2; v++)
        for (u32 lane = 0; lane < 4; lane++) m(0x1C00 + lane * 4, 0);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 5 && stub.captured_vertices[1][3] == 0 &&
          stub.captured_vertices[1][35] == 0,
          "explicit all-zero DATA4F preserves position W and attribute alpha");
    /* Resistance's movie player: a QUADS group whose positions are DATA2S on
     * ATTR0 (0x1900, x in the low half), each vertex's ATTR1 written first and
     * the colour/UV set once as constants. The single ATTR0 word completes the
     * position, as on hardware; only DATA3F/DATA4F positions used to emit, and
     * every movie frame drew nothing. */
    m(M_BEGIN_END, 8u);
    m(0x1C20, f32_bits(1)); m(0x1C24, f32_bits(1)); m(0x1C28, f32_bits(1)); m(0x1C2C, f32_bits(1));
    m(0x1898, f32_bits(1)); m(0x189C, f32_bits(0.9f));
    const u32 quad[4] = { 0x00000000u, 0x02D00000u, 0x02D00500u, 0x00000500u };
    for (u32 i = 0; i < 4; i++) { m(0x1904, quad[i]); m(0x1900, quad[i]); }
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 6 && stub.draw_vertices == 4 && stub.draw_indices == 6,
          "DATA2S positions emit a vertex each (draws %d, %u verts)",
          stub.n_draw, stub.draw_vertices);
    CHECK(stub.captured_vertices[2][0] == 1280 && stub.captured_vertices[2][1] == 720 &&
          stub.captured_vertices[2][3] == 1 && stub.captured_vertices[2][4] == 1280,
          "DATA2S position is (x low half, y high half, 0, 1) with ATTR1 current");
    /* The other single-word encodings of ATTR0 complete a position too, and a
     * two-word one completes on its last word only. */
    m(M_BEGIN_END, 5u);
    for (u32 i = 0; i < 3; i++) m(0x1940, 0x01020304u);           /* DATA4UB */
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 7 && stub.draw_vertices == 3, "DATA4UB ATTR0 emits per write");
    m(M_BEGIN_END, 5u);
    for (u32 i = 0; i < 3; i++) { m(0x1880, f32_bits(1)); m(0x1884, f32_bits(2)); } /* DATA2F */
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 8 && stub.draw_vertices == 3, "DATA2F ATTR0 emits on its Y word");
    m(M_BEGIN_END, 5u);
    for (u32 i = 0; i < 3; i++) m(0x1E40, f32_bits((float)i));    /* DATA1F */
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 9 && stub.draw_vertices == 3, "DATA1F ATTR0 emits per write");
    m(M_BEGIN_END, 5u);
    for (u32 i = 0; i < 3; i++) { m(0x1980, 0x00020001u); m(0x1984, 0x00010000u); } /* DATA4S */
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 10 && stub.draw_vertices == 3 &&
          stub.captured_vertices[2][0] == 1 && stub.captured_vertices[2][1] == 2 &&
          stub.captured_vertices[2][3] == 1,
          "DATA4S ATTR0 emits on its second word only (%u verts)", stub.draw_vertices);
    m(M_BEGIN_END, 5u);
    for (u32 i = 0; i < 3; i++) { m(0x0A80, 0x7FFF7FFFu); m(0x0A84, 0x7FFF0000u); } /* SCALED4S */
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 11 && stub.draw_vertices == 3,
          "SCALED4S ATTR0 emits on its second word only (%u verts)", stub.draw_vertices);
    /* Outside BEGIN/END the same writes are only current values. */
    m(0x1900, 0x00100010u); m(0x1940, 0x01020304u);
    CHECK(stub.n_draw == 11, "ATTR0 writes outside BEGIN/END do not draw");
    engine_down();
}

static void test_immediate_packed_zero_and_inline(void)
{
    const u32 packed[] = {0x194Cu, 0x1998u, 0x0A98u};
    for (u32 k = 0; k < 3; k++) {
        engine_up();
        m(packed[k], 0);
        if (k) m(packed[k] + 4, 0);
        m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
        immediate_vertex(0,0,0,0); immediate_vertex(1,0,0,0);
        immediate_vertex(0,1,0,0);
        m(M_BEGIN_END, 0);
        CHECK(stub.n_draw == 1 && stub.captured_vertices[0][15] == 0,
              "packed all-zero method 0x%X preserves explicit alpha", packed[k]);
        engine_down();
    }
    engine_up();
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    m(M_INLINE_ARRAY, 0); /* shorter than declared stride */
    immediate_vertex(0,0,0,0); immediate_vertex(1,0,0,0);
    immediate_vertex(0,1,0,0);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 0, "short inline stream mixed with immediate rejects group");
    m(M_VTXFMT, 0); /* no enabled inline attribute */
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    m(M_INLINE_ARRAY, 0);
    immediate_vertex(0,0,0,0); immediate_vertex(1,0,0,0);
    immediate_vertex(0,1,0,0);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 0, "undeclared inline stream mixed with immediate rejects group");
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    immediate_vertex(0,0,0,0); immediate_vertex(1,0,0,0);
    immediate_vertex(0,1,0,0);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 1, "BEGIN clears rejected inline source state");
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    immediate_vertex(0,0,0,0); immediate_vertex(1,0,0,0);
    immediate_vertex(0,1,0,0);
    for (u32 i = 0; i <= RSX_DSP_INLINE_MAX_BYTES / 4u; i++)
        m(M_INLINE_ARRAY, 0);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 1, "overflowed inline stream mixed with immediate rejects group");
    m(M_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
    immediate_vertex(0,0,0,0); immediate_vertex(1,0,0,0);
    immediate_vertex(0,1,0,0);
    m(M_BEGIN_END, 0);
    CHECK(stub.n_draw == 2, "BEGIN recovers after mixed inline overflow");
    engine_down();
}

/* ---- clears limited to the clip and the scissor ---------------------------- */

/* What the rectangle hooks were asked for. */
static struct {
    int n_color, n_depth;
    u32 color_surface, depth;
    u32 color_rect[4], depth_rect[4];
    u32 depth_flags;
} g_rect;

static void stub_clear_color_rect(void* u, u32 s, const float rgba[4],
                                  u32 x, u32 y, u32 w, u32 h)
{
    (void)u; (void)rgba;
    g_rect.n_color++;
    g_rect.color_surface = s;
    g_rect.color_rect[0] = x; g_rect.color_rect[1] = y;
    g_rect.color_rect[2] = w; g_rect.color_rect[3] = h;
}

static void stub_clear_ds_rect(void* u, u32 d, u32 f, float z, u8 st,
                               u32 x, u32 y, u32 w, u32 h)
{
    (void)u; (void)z; (void)st;
    g_rect.n_depth++;
    g_rect.depth = d;
    g_rect.depth_flags = f;
    g_rect.depth_rect[0] = x; g_rect.depth_rect[1] = y;
    g_rect.depth_rect[2] = w; g_rect.depth_rect[3] = h;
}

#define RECT_IS(r, x, y, w, h) ((r)[0] == (x) && (r)[1] == (y) && (r)[2] == (w) && (r)[3] == (h))

/* RSX clears what the surface clip and the scissor let through, nothing
 * else. Resistance's co-op split screen renders both players' views into one
 * 2x1 antialiased 1280x720 scene target (2560x720 samples): scissor 0,0
 * 640x720, clear, player 1's view; scissor 640,0 640x720, clear, player 2's.
 * Cleared whole, the second clear wiped player 1's view and the left half of
 * the screen was black under the HUD. */
static void test_clear_rect(void)
{
    printf("-- clears limited to the clip and the scissor\n");
    static rsx_draw_backend be;
    be = g_stub_backend;
    be.clear_color_rect = stub_clear_color_rect;
    be.clear_depth_stencil_rect = stub_clear_ds_rect;

    /* The scissor on the right half of a 256x256 surface: a split-screen
     * view's clear leaves the other view alone. */
    engine_up_with(&be);
    memset(&g_rect, 0, sizeof g_rect);
    m(M_SCISSOR_H, (128u << 16) | 128u);
    m(M_SCISSOR_V, 256u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(g_rect.n_color == 1 && stub.n_clear_color == 0 &&
          RECT_IS(g_rect.color_rect, 128u, 0u, 128u, 256u) &&
          g_rect.color_surface == stub.last_created_color,
          "a colour clear under a right-half scissor clears 128,0 128x256 only"
          " (%d rect, %d whole; %u,%u %ux%u)", g_rect.n_color, stub.n_clear_color,
          g_rect.color_rect[0], g_rect.color_rect[1], g_rect.color_rect[2],
          g_rect.color_rect[3]);

    /* A scissor covering the surface, or none, is a whole clear the backend
     * can fold into the next pass. */
    m(M_SCISSOR_H, 4096u << 16);
    m(M_SCISSOR_V, 4096u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(g_rect.n_color == 1 && stub.n_clear_color == 1,
          "a scissor covering the surface clears it whole (%d rect, %d whole)",
          g_rect.n_color, stub.n_clear_color);

    /* A scissor entirely outside the surface clears nothing. */
    m(M_SCISSOR_H, (64u << 16) | 300u);
    m(M_SCISSOR_V, 64u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(g_rect.n_color == 1 && stub.n_clear_color == 1,
          "a scissor outside the surface clears nothing (%d rect, %d whole)",
          g_rect.n_color, stub.n_clear_color);

    /* So does one written empty, and not as a whole-surface clear. */
    m(M_SCISSOR_H, (0u << 16) | 16u);
    m(M_SCISSOR_V, 256u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(g_rect.n_color == 1 && stub.n_clear_color == 1,
          "a written zero-width scissor clears nothing (%d rect, %d whole)",
          g_rect.n_color, stub.n_clear_color);
    engine_down();

    /* The co-op frame: player 1's view under a left-half scissor, then
     * player 2's clear under a right-half one, in the 2x1 antialiased scene. */
    engine_up_with(&be);
    memset(&g_rect, 0, sizeof g_rect);
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_ZETA_OFFSET, ZETA_OFFSET);
    m(M_SURFACE_FORMAT, 8u | (2u << 5) | (3u << 12));   /* A8R8G8B8, Z24S8, 2x1 */
    m(M_SURFACE_CLIP_H, 1280u << 16);
    m(M_SURFACE_CLIP_V, 720u << 16);
    m(M_COLOR_A_OFFSET, 0x200000u);
    m(M_SCISSOR_H, 640u << 16);
    m(M_SCISSOR_V, 720u << 16);
    m(M_CLEAR_BUFFERS, 0xF3u);
    draw_triangle();
    const u32 scene_color = stub.bound_surface, scene_depth = stub.bound_depth;
    m(M_SCISSOR_H, (640u << 16) | 640u);
    const int color_whole = stub.n_clear_color, depth_whole = stub.n_clear_ds;
    m(M_CLEAR_BUFFERS, 0xF3u);
    CHECK(stub.n_clear_color == color_whole && stub.n_clear_ds == depth_whole &&
          g_rect.color_surface == scene_color && g_rect.depth == scene_depth &&
          RECT_IS(g_rect.color_rect, 1280u, 0u, 1280u, 720u) &&
          RECT_IS(g_rect.depth_rect, 1280u, 0u, 1280u, 720u),
          "player 2's clear under scissor 640,0 640x720 leaves player 1's half:"
          " colour %u,%u %ux%u, depth %u,%u %ux%u samples (%d/%d whole)",
          g_rect.color_rect[0], g_rect.color_rect[1], g_rect.color_rect[2],
          g_rect.color_rect[3], g_rect.depth_rect[0], g_rect.depth_rect[1],
          g_rect.depth_rect[2], g_rect.depth_rect[3],
          stub.n_clear_color - color_whole, stub.n_clear_ds - depth_whole);

    /* The composite then binds the same zeta from a 1280x720 target that is
     * not antialiased and clears it at that clip. Only the clip limits it,
     * not the scissor, so it stays a whole clear: made partial, it cost every
     * frame a pass of its own (the campaign fell from ~30 fps to ~1). */
    m(M_SCISSOR_H, 1280u << 16);
    m(M_SURFACE_FORMAT, 8u | (2u << 5));                /* the composite: 1x */
    m(M_COLOR_A_OFFSET, 0x600000u);
    const int whole_before = stub.n_clear_ds, zrects_before = g_rect.n_depth;
    m(M_CLEAR_BUFFERS, 0x03u);                          /* depth and stencil */
    CHECK(scene_depth != 0 && g_rect.n_depth == zrects_before &&
          stub.n_clear_ds == whole_before + 1,
          "the 1x 1280x720 composite's depth clear of the 2560x720 scene zeta"
          " stays whole (%d rect, %d whole)", g_rect.n_depth - zrects_before,
          stub.n_clear_ds - whole_before);

    /* A zeta only ever bound at a small clip -- a shadow map in a target
     * the canvas' size -- is still cleared whole: nothing past its clip was
     * ever drawn, and a whole clear stays a load action. */
    m(M_ZETA_OFFSET, ZETA_OFFSET + 0x400000u);
    m(M_SURFACE_CLIP_H, 256u << 16);
    m(M_SURFACE_CLIP_V, 256u << 16);
    m(M_COLOR_A_OFFSET, 0x700000u);
    m(M_SCISSOR_H, 256u << 16);
    m(M_SCISSOR_V, 256u << 16);
    const int rects_before = g_rect.n_depth, wholes_before = stub.n_clear_ds;
    m(M_CLEAR_BUFFERS, 0x03u);
    CHECK(g_rect.n_depth == rects_before && stub.n_clear_ds == wholes_before + 1,
          "a zeta only bound at its 256x256 clip is cleared whole (%d rect, %d whole)",
          g_rect.n_depth - rects_before, stub.n_clear_ds - wholes_before);
    engine_down();

    /* A backend without the rectangle hooks keeps the whole-target clear. */
    engine_up();
    m(M_SCISSOR_H, (128u << 16) | 128u);
    m(M_SCISSOR_V, 256u << 16);
    m(M_CLEAR_BUFFERS, 0xF0u);
    CHECK(stub.n_clear_color == 1,
          "without clear_color_rect a scissored clear falls back to a whole one (%d)",
          stub.n_clear_color);
    engine_down();
}

/* ---- one own-target copy a pass ------------------------------------------ */

/* A draw sampling the colour target it writes gets a copy of it. The copy is
 * made once per pass (a run of draws and clears into one colour set and zeta)
 * and shared by every such draw in it; a new pass, a frame, a clear of the
 * target or a guest write into it makes the next one.
 * sharing is opt-in (PS3RECOMP_ENG_FEEDBACK_PER_PASS=1); by default every
 * draw takes its own. The suite is run both ways and `per` is what the run
 * expects: one copy a draw by default, one a pass when opted in. */
static int g_fb_copies;
static rsx_draw_backend g_fb_backend;

static u32 fb_snapshot(void* u, u32 surface)
{ (void)u; (void)surface; g_fb_copies++; return stub_handle(); }

static void fb_up(void)
{
    g_fb_backend = g_stub_backend;
    g_fb_backend.color_snapshot = fb_snapshot;
    engine_up_with(&g_fb_backend);
    g_fb_copies = 0;
    /* A8R8G8B8 pitch-linear 256x256 target at 0x40000, unit 0 sampling it. */
    m(M_SURFACE_FORMAT, 0x148);
    m(M_COLOR_A_PITCH, 1024);
    bind_texture_unit(RSX_LOCATION_LOCAL, 0x40000u);
    m(M_TEX_UNIT + 0x18, (256u << 16) | 256u);
    m(0x1840, 1024);                        /* the unit's pitch */
}

static void test_feedback_per_pass(void)
{
    const char* e = getenv("PS3RECOMP_ENG_FEEDBACK_PER_PASS");
    const int shared = e && *e && atoi(e) != 0;
    const int per = !shared;
    printf("-- own-target copies%s\n", shared ? " (one a pass, opted in)" : " (one a draw, the default)");

    /* Several draws in one pass share a copy. */
    fb_up();
    draw_triangle();
    const u32 first = stub.bound_tex[0];
    draw_triangle();
    const u32 second = stub.bound_tex[0];
    draw_triangle();
    const u32 third = stub.bound_tex[0];
    CHECK(stub.n_draw == 3 && g_fb_copies == (per ? 3 : 1),
          "three own-target draws in one pass take %d copy(ies) (%d)",
          per ? 3 : 1, g_fb_copies);
    CHECK(per ? (first != second && second != third) : (first == second && second == third),
          "%s", per ? "each draw samples its own copy"
                    : "every draw in the pass samples the one copy");
    CHECK(first && (per ? !stub.alive[first] && !stub.alive[second] : stub.alive[first]),
          "%s", per ? "a copy the next draw replaced is released"
                    : "the shared copy stays alive through the pass");
    engine_down();
    CHECK(!stub.alive[third], "shutdown releases the last copy");

    /* A change of target set between them starts a second pass. */
    fb_up();
    draw_triangle();
    draw_triangle();
    m(M_COLOR_A_OFFSET, 0x90000u);          /* another target; unit 0 samples 0x40000 */
    draw_triangle();
    m(M_COLOR_A_OFFSET, 0x40000u);
    draw_triangle();
    draw_triangle();
    CHECK(stub.n_draw == 5 && g_fb_copies == (per ? 4 : 2),
          "a target-set change in between makes a second copy (%d, want %d)",
          g_fb_copies, per ? 4 : 2);
    engine_down();

    /* A change of zeta alone is a new pass too. */
    fb_up();
    draw_triangle();
    m(M_CONTEXT_DMA_ZETA, DMA_LOCAL);
    m(M_ZETA_OFFSET, 0x200000u);
    draw_triangle();
    draw_triangle();
    CHECK(stub.n_draw == 3 && g_fb_copies == (per ? 3 : 2),
          "a zeta change in between makes a second copy (%d, want %d)",
          g_fb_copies, per ? 3 : 2);
    engine_down();

    /* A presented frame ends the pass: the next one never samples the last
     * frame's copy. */
    fb_up();
    draw_triangle();
    draw_triangle();
    rsx_draw_engine_present();
    draw_triangle();
    draw_triangle();
    CHECK(stub.n_draw == 4 && g_fb_copies == (per ? 4 : 2),
          "a presented frame makes a new copy (%d, want %d)", g_fb_copies, per ? 4 : 2);
    engine_down();

    /* A clear of the target retires the copy. */
    fb_up();
    draw_triangle();
    draw_triangle();
    const u32 before = stub.bound_tex[0];
    m(M_CLEAR_BUFFERS, 0xF0u);
    draw_triangle();
    draw_triangle();
    CHECK(stub.n_draw == 4 && g_fb_copies == (per ? 4 : 2) && stub.bound_tex[0] != before,
          "a clear of the target makes a new copy (%d, want %d)", g_fb_copies, per ? 4 : 2);
    CHECK(!stub.alive[before], "the copy from before the clear was released");
    engine_down();

    /* A clear that leaves the colour alone (depth only) keeps the copy. */
    fb_up();
    draw_triangle();
    m(M_CLEAR_BUFFERS, 0x01u);              /* depth only */
    draw_triangle();
    CHECK(stub.n_draw == 2 && g_fb_copies == (per ? 2 : 1),
          "a depth-only clear does not retire the colour copy (%d, want %d)",
          g_fb_copies, per ? 2 : 1);
    engine_down();

    /* A write into the target's bytes by the guest (a 2D transfer) retires it. */
    fb_up();
    draw_triangle();
    draw_triangle();
    rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL, 0x40000u, 1024u, 4u, 4u);
    draw_triangle();
    draw_triangle();
    CHECK(stub.n_draw == 4 && g_fb_copies == (per ? 4 : 2),
          "a guest write into the target makes a new copy (%d, want %d)",
          g_fb_copies, per ? 4 : 2);
    engine_down();
}

/* Runs `body` with stderr captured into `out` (NUL-terminated, truncated). */
static void capture_stderr(void (*body)(void), char* out, size_t cap)
{
    fflush(stderr);
    FILE* tmp = tmpfile();
    const int saved = dup(2);
    if (!tmp || saved < 0) { out[0] = 0; body(); return; }
    dup2(fileno(tmp), 2);
    body();
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    rewind(tmp);
    const size_t n = fread(out, 1, cap - 1, tmp);
    out[n] = 0;
    fclose(tmp);
}

static void churn_body(void)
{
    engine_up();
    m(M_CLEAR_BUFFERS, 0xF0u);                 /* first colour target: new */
    for (int i = 0; i < 3; i++) {              /* size flips back and forth */
        m(M_SURFACE_CLIP_H, 512u << 16);
        m(M_SURFACE_CLIP_V, 512u << 16);
        m(M_CLEAR_BUFFERS, 0xF0u);
        m(M_SURFACE_CLIP_H, 256u << 16);
        m(M_SURFACE_CLIP_V, 256u << 16);
        m(M_CLEAR_BUFFERS, 0xF0u);
    }
    engine_down();                             /* the final report */
}

static void test_target_churn(void)
{
    printf("-- render-target churn counter\n");
    static char log[16384];

    unsetenv("PS3RECOMP_RSX_TARGET_CHURN");
    capture_stderr(churn_body, log, sizeof log);
    CHECK(!strstr(log, "[target churn]"), "off by default: no churn report");
    const int creates_off = stub.n_color_create;

    setenv("PS3RECOMP_RSX_TARGET_CHURN", "1", 1);
    capture_stderr(churn_body, log, sizeof log);
    unsetenv("PS3RECOMP_RSX_TARGET_CHURN");
    CHECK(stub.n_color_create == creates_off,
          "counting changes no engine behaviour (%d vs %d creates)",
          stub.n_color_create, creates_off);
    char want[64];
    snprintf(want, sizeof want, "creates=%d ", stub.n_color_create);
    CHECK(strstr(log, want) != NULL, "the summary counts every creation (%s)\n%s", want, log);
    CHECK(strstr(log, "color 0:0x00040000 new -> ") != NULL,
          "the first target at the address is reported as new\n%s", log);
    CHECK(strstr(log, "256x256 -> fmt") && strstr(log, "512x512 -> fmt"),
          "both size transitions are reported\n%s", log);
}

/* ---- PS3RECOMP_RSX_SINGLE_PRESENT: one present per flip ----------------- */

/* Runs in its own process (main's "single" mode): the switch is read once. */
static void test_single_present(void)
{
    printf("-- single present\n");
    engine_up();
    m(M_CLEAR_BUFFERS, 0xF0u);
    const int before = stub.n_present;
    m(0xE944u, 0);                          /* the FIFO reaches a flip: the engine presents it */
    CHECK(stub.n_present == before + 1, "the flip method presents once");
    rsx_draw_engine_present();              /* the host frame clock presents the same flip */
    CHECK(stub.n_present == before + 1, "a host present right after the engine's is skipped");
    rsx_draw_engine_present();              /* no newer flip: a host present still presents */
    CHECK(stub.n_present == before + 2, "a host present with no engine flip before it presents");
    m(0xE944u, 1);
    m(0xE944u, 0);                          /* two flips between host presents */
    CHECK(stub.n_present == before + 4, "each flip method presents");
    rsx_draw_engine_present();
    CHECK(stub.n_present == before + 4, "one host present after them is skipped");
    engine_down();
}

/* SET_TEXTURE_FILTER min 7 / mag 4 are the convolution kernels. Treating
 * them as nearest turns a small magnified texture into blocks; the host
 * sampler maps them to linear like the other smoothing filters. */
static void test_convolution_sampler_filters(void)
{
    printf("-- convolution sampler filters\n");
    engine_up();
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET);
    m(M_TEX_UNIT + 0x14, (4u << 24) | (7u << 16));
    draw_triangle();
    CHECK(stub.bound_mask == 1u &&
          stub.last_samplers[0].min_linear && stub.last_samplers[0].mag_linear &&
          stub.last_samplers[0].mip_linear,
          "convolution min/mag filters select linear sampling");
    m(M_TEX_UNIT + 0x14, (2u << 24) | (2u << 16));
    draw_triangle();
    CHECK(stub.last_samplers[0].min_linear && stub.last_samplers[0].mag_linear &&
          !stub.last_samplers[0].mip_linear,
          "linear filters keep linear sampling without mip linearity");
    m(M_TEX_UNIT + 0x14, 0u);
    draw_triangle();
    CHECK(!stub.last_samplers[0].min_linear && !stub.last_samplers[0].mag_linear,
          "nearest filters stay point sampled");
    engine_down();
}

/* The built-in pixel shader is used when no fragment program is resident,
 * and it must still obey the alpha test: a title can render with fixed
 * function colours and alpha-test cutouts at the same time. */
static void test_fixed_function_alpha_test(void)
{
    printf("-- fixed-function alpha test\n");
    engine_up();
    m(M_FP_OFFSET, 0u);                 /* no guest fragment program */
    m(M_ALPHA_TEST_ENABLE, 1u);
    m(M_ALPHA_FUNC, 0x0204u);           /* GREATER */
    const int before = stub.n_pipeline_create;
    draw_triangle();
    CHECK(stub.n_pipeline_create == before + 1 && stub.n_draw == 1,
          "fixed-function draw builds and executes a pipeline");
    CHECK(strstr(stub.last_ps, "fp_alpha.x") != NULL &&
          strstr(stub.last_ps, "discard;") != NULL,
          "fixed-function pipeline applies the alpha test\n%s", stub.last_ps);
    m(M_ALPHA_FUNC, 0x0207u);           /* ALWAYS */
    draw_triangle();
    CHECK(stub.n_pipeline_create == before + 2 &&
          strstr(stub.last_ps, "discard;") == NULL,
          "ALWAYS leaves the fixed-function output untested");
    engine_down();
}

/* FILTER[31:28] all set on an uncompressed 8-bit format means the texture
 * bytes are two's complement. Uploading them as UNORM folds negative values
 * into bright positives; the host texture must be a signed format instead. */
static void test_signed_8bit_textures(void)
{
    printf("-- signed 8-bit textures\n");
    engine_up();
    bind_texture_unit(RSX_LOCATION_MAIN, TEX_OFFSET);
    memset(vm_base + TEX_OFFSET, 0xFF, 64);
    m(M_TEX_UNIT + 0x14, 0xF0000000u);
    draw_triangle();
    CHECK(stub.bound_mask == 1u &&
          stub.last_texture_format == RSX_BE_FMT_R8G8B8A8_SNORM,
          "signed A8R8G8B8 texture is created as SNORM (format %u)",
          (unsigned)stub.last_texture_format);
    m(M_TEX_UNIT + 0x14, 0u);
    draw_triangle();
    CHECK(stub.last_texture_format == RSX_BE_FMT_R8G8B8A8,
          "unsigned A8R8G8B8 texture stays UNORM (format %u)",
          (unsigned)stub.last_texture_format);
    engine_down();
}

/* A display buffer may have more lines than the video mode shows. */
static void test_shown_lines(void)
{
    CHECK(rsx_draw_engine_shown_lines(1280, 768) == 768, "no video mode set: the whole surface is shown");
    rsx_draw_engine_set_video_mode(1280, 720);
    CHECK(rsx_draw_engine_shown_lines(1280, 768) == 720, "1280x768 in 720p: 720 lines are shown");
    CHECK(rsx_draw_engine_shown_lines(1280, 720) == 720 && rsx_draw_engine_shown_lines(1280, 640) == 640,
          "a surface within the mode is shown whole");
    CHECK(rsx_draw_engine_shown_lines(2560, 1440) == 1440, "a multisampled surface is shown whole");
    rsx_draw_engine_set_video_mode(0, 0);
}

/* ---- a surface clip origin ----------------------------------------------- */

/* A level of a blur pyramid: drawn into a part of a wide surface through the
 * clip origin, then sampled at that part's own address. */
static void test_clip_origin(void)
{
    printf("-- surface clip origin\n");
    engine_up();
    m(M_SURFACE_FORMAT, 0x148u);               /* A8R8G8B8, no zeta, linear */
    m(M_COLOR_A_PITCH, 2048u);
    draw_triangle();
    const u32 whole = stub.bound_surface;
    const int made = stub.n_color_create;

    m(M_SURFACE_CLIP_H, (128u << 16) | 64u);
    m(M_SURFACE_CLIP_V, (64u << 16) | 32u);
    m(0x02B8, (32u << 16) | 64u);              /* SET_WINDOW_OFFSET: the same origin */
    draw_triangle();
    const u32 level = stub.bound_surface;
    CHECK(level != whole && stub.alive[whole] && stub.n_color_create == made + 1 &&
          stub.color_w == 128 && stub.color_h == 64,
          "a clip origin draws into a target of its own (%ux%u)", stub.color_w, stub.color_h);

    /* Back to another target, and sample the level where it lies. */
    m(M_SURFACE_CLIP_H, 256u << 16); m(M_SURFACE_CLIP_V, 256u << 16); m(0x02B8, 0);
    m(M_COLOR_A_OFFSET, 0xC0000u);
    bind_texture_unit(RSX_LOCATION_LOCAL, 0x40000u + 32u * 2048u + 64u * 4u);
    m(M_TEX_UNIT + 0x04, 1u | (2u << 4) | (0xA5u << 8) | (1u << 16));
    m(M_TEX_UNIT + 0x18, (128u << 16) | 64u);
    m(0x1840, 2048u);
    const int uploads = stub.n_texture_upload;
    draw_triangle();
    CHECK(stub.bound_tex[0] == level && stub.n_texture_upload == uploads,
          "a texture at the clipped part's address is that target");
    engine_down();

    /* A window offset that says something else: the surface's own origin. */
    engine_up();
    m(M_SURFACE_FORMAT, 0x148u);
    m(M_COLOR_A_PITCH, 2048u);
    draw_triangle();
    const u32 before = stub.bound_surface;
    m(M_SURFACE_CLIP_H, (256u << 16) | 64u);
    m(M_SURFACE_CLIP_V, (256u << 16) | 32u);
    draw_triangle();
    CHECK(stub.bound_surface == before, "another window offset keeps the surface's origin");
    engine_down();
}

/* ---- a surface inside another, and a texture over part of one ------------- */

static struct { int n; u32 dst, dx, dy, src, sx, sy, w, h; } g_copied;
static void stub_color_copy(void* u, u32 dst, u32 dx, u32 dy, u32 src, u32 sx, u32 sy, u32 w, u32 h)
{
    (void)u;
    g_copied.n++;
    g_copied.dst = dst; g_copied.dx = dx; g_copied.dy = dy;
    g_copied.src = src; g_copied.sx = sx; g_copied.sy = sy; g_copied.w = w; g_copied.h = h;
}

static void surface_at(u32 offset, u32 w, u32 h)
{
    m(M_COLOR_A_OFFSET, offset);
    m(M_SURFACE_CLIP_H, w << 16);
    m(M_SURFACE_CLIP_V, h << 16);
}

static void test_nested_surfaces(void)
{
    printf("-- a surface inside another\n");
    const u32 whole_at = 0x40000u, part_at = whole_at + 128u * 2048u + 64u * 4u;
    rsx_draw_backend be = g_stub_backend;
    be.color_copy = stub_color_copy;
    engine_up_with(&be);
    memset(&g_copied, 0, sizeof g_copied);
    m(M_SURFACE_FORMAT, 0x148u);               /* A8R8G8B8, no zeta, linear */
    m(M_COLOR_A_PITCH, 2048u);
    surface_at(whole_at, 256, 256);
    draw_triangle();
    const u32 whole = stub.bound_surface;
    surface_at(part_at, 128, 64);
    draw_triangle();
    const u32 part = stub.bound_surface;
    CHECK(part != whole && g_copied.n == 1 && g_copied.dst == part && g_copied.src == whole &&
          !g_copied.dx && !g_copied.dy && g_copied.sx == 64 && g_copied.sy == 128 &&
          g_copied.w == 128 && g_copied.h == 64,
          "a view inside a surface starts with what is there (%d copies)", g_copied.n);
    draw_triangle();
    CHECK(g_copied.n == 1, "once a pass, not once a draw (%d)", g_copied.n);

    surface_at(whole_at, 256, 256);
    draw_triangle();
    CHECK(g_copied.n == 2 && g_copied.dst == whole && g_copied.src == part &&
          g_copied.dx == 64 && g_copied.dy == 128 && !g_copied.sx && !g_copied.sy &&
          g_copied.w == 128 && g_copied.h == 64,
          "and the whole takes the view over at 64,128 before the next draw on it (%d)", g_copied.n);
    surface_at(0x100000u, 256, 256);
    draw_triangle();
    surface_at(whole_at, 256, 256);
    draw_triangle();
    CHECK(g_copied.n == 2, "but not what it has already (%d)", g_copied.n);

    /* Sampled and shown, the whole is up to date too. */
    surface_at(part_at, 128, 64);
    draw_triangle();
    surface_at(0x100000u, 256, 256);
    bind_texture_unit(RSX_LOCATION_LOCAL, whole_at);
    m(M_TEX_UNIT + 0x18, (256u << 16) | 256u);
    m(0x1840, 2048u);
    draw_triangle();
    CHECK(g_copied.n == 4 && g_copied.dst == whole && stub.bound_tex[0] == whole,
          "a texture over the whole sees the view (%d)", g_copied.n);
    m(M_TEX_UNIT + 0x0C, 0);
    surface_at(part_at, 128, 64);
    draw_triangle();
    rsx_draw_engine_set_display_buffer(0, 0, whole_at, 2048, 256, 256);
    rsx_draw_engine_present_buffer(0);
    CHECK(g_copied.n == 5 && g_copied.dst == whole && presented_surface == whole,
          "and so does the screen (%d)", g_copied.n);

    /* A transfer is a write too: the whole takes it over before the next draw,
     * and nothing older comes back over it. A transfer out reads the whole. */
    rsx_draw_engine_guest_wrote(0, part_at, 2048, 128, 64);
    CHECK(g_copied.n == 5 && g_written.surface == part, "a transfer into the view (%d)", g_copied.n);
    surface_at(whole_at, 256, 256);
    draw_triangle();
    CHECK(g_copied.n == 6 && g_copied.dst == whole && g_copied.src == part, "reaches the whole (%d)", g_copied.n);
    surface_at(part_at, 128, 64);
    draw_triangle();
    CHECK(g_copied.n == 7 && g_copied.dst == part, "the view takes the draw on the whole (%d)", g_copied.n);
    rsx_draw_engine_guest_read(0, whole_at, 2048, 256, 256);
    CHECK(g_copied.n == 8 && g_copied.dst == whole, "a transfer out of the whole has the view (%d)", g_copied.n);

    /* Rows that do not line up are other memory. */
    surface_at(whole_at, 256, 256);
    draw_triangle();
    const int before = g_copied.n;
    m(M_COLOR_A_PITCH, 1024u);
    surface_at(whole_at + 0x10000u, 64, 64);
    draw_triangle();
    CHECK(g_copied.n == before, "another pitch takes nothing over (%d)", g_copied.n - before);

    /* A texture addressed 0..1 over part of a surface gets a copy of that part. */
    m(M_COLOR_A_PITCH, 2048u);
    surface_at(whole_at, 256, 256);
    draw_triangle();
    surface_at(0x100000u, 256, 256);
    draw_triangle();
    bind_texture_unit(RSX_LOCATION_LOCAL, whole_at);
    m(M_TEX_UNIT + 0x18, (128u << 16) | 64u);
    m(0x1840, 2048u);
    g_copied.n = 0;
    draw_triangle();
    const u32 win = stub.bound_tex[0];
    CHECK(g_copied.n == 1 && g_copied.src == whole && g_copied.dst == win && win != whole &&
          !(g_copied.dx | g_copied.dy | g_copied.sx | g_copied.sy) &&
          g_copied.w == 128 && g_copied.h == 64 && stub.color_w == 128 && stub.color_h == 64,
          "a 128x64 texture over a 256x256 surface is a copy of its top left (%d)", g_copied.n);
    draw_triangle();
    CHECK(g_copied.n == 1 && stub.bound_tex[0] == win, "taken once (%d)", g_copied.n);
    m(M_TEX_UNIT + 0x0C, 0);
    surface_at(whole_at, 256, 256);
    draw_triangle();
    surface_at(0x100000u, 256, 256);
    m(M_TEX_UNIT + 0x0C, 0x80000000u);
    draw_triangle();
    CHECK(g_copied.n == 2 && stub.bound_tex[0] == win, "again after a draw on the surface (%d)", g_copied.n);
    m(M_TEX_UNIT + 0x0C, 0);
    surface_at(part_at, 128, 64);
    draw_triangle();
    g_copied.n = 0;
    surface_at(0x100000u, 256, 256);
    m(M_TEX_UNIT + 0x0C, 0x80000000u);
    draw_triangle();
    CHECK(g_copied.n == 2 && g_copied.dst == win && g_copied.src == whole,
          "and after one on a view inside it (%d)", g_copied.n);
    m(0x1840, 1024u);
    draw_triangle();
    CHECK(g_copied.n == 2 && stub.bound_tex[0] == whole, "rows of another pitch bind the surface (%d)", g_copied.n);
    engine_down();

    /* A texture smaller than the surface it names reads the top left of it:
     * its texel coordinates count in the surface. */
    engine_up();
    be = g_stub_backend;
    be.pipeline_create = wpos_capture_pipeline;
    rsx_draw_engine_set_backend(&be);
    u8 vp[16];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 1);
    m(0x1E9C, 0);                                    /* TRANSFORM_PROGRAM_LOAD */
    for (u32 i = 0; i < 4; i++) { u32 w; memcpy(&w, vp + i * 4, 4); m(0xB80 + i * 4, w); }
    m(0x1EA0, 0);                                    /* TRANSFORM_PROGRAM_START */
    rsx_test_fp_tex_r0_tc0(vm_base + WPOS_FP_OFFSET, 0);
    m(M_FP_OFFSET, WPOS_FP_OFFSET | 2u);
    m(0x1D60, 0x40u);                                /* SHADER_CONTROL: fp32 exports */
    m(M_SURFACE_FORMAT, 0x148u);
    m(M_COLOR_A_PITCH, 2048u);
    surface_at(whole_at, 256, 256);
    draw_triangle();
    surface_at(0x100000u, 256, 256);
    for (u32 k = 0; k < 2; k++) {
        bind_texture_unit(RSX_LOCATION_LOCAL, k ? 0x180000u : whole_at);
        m(M_TEX_UNIT + 0x04, 1u | (2u << 4) | (0xE5u << 8) | (1u << 16));   /* A8R8G8B8, linear, texels */
        m(M_TEX_UNIT + 0x18, (128u << 16) | 64u);
        m(0x1840, 2048u);
        draw_triangle();
        CHECK(strstr(g_wpos_ps, k ? " * float2(0.0078125, 0.015625)" : " * float2(0.00390625, 0.00390625)"),
              "a 128x64 texture %s", k ? "of its own is divided by its size"
                                       : "over a 256x256 surface is divided by the surface's");
    }
    m(M_FP_OFFSET, 0);
    engine_down();
}

/* ---- a depth-only pass over a real surface's address ---------------------- */

static void test_depth_only_target(void)
{
    printf("-- depth-only target\n");
    engine_up();
    m(M_SURFACE_FORMAT, 0x148u);               /* A8R8G8B8, no zeta, linear */
    m(M_COLOR_A_PITCH, 1024u);
    draw_triangle();
    const u32 real = stub.bound_surface;

    m(M_COLOR_A_PITCH, 64u);                   /* 256 pixels do not fit in 64 bytes */
    draw_triangle();
    const u32 own = stub.bound_surface;
    CHECK(own != real && stub.alive[real], "a pitch too small for the width draws into an image of its own");
    draw_triangle();
    CHECK(stub.bound_surface == own, "the next such draw keeps it");

    m(M_COLOR_A_PITCH, 1024u);
    m(M_COLOR_A_OFFSET, 0xC0000u);
    bind_texture_unit(RSX_LOCATION_LOCAL, 0x40000u);
    m(M_TEX_UNIT + 0x04, 1u | (2u << 4) | (0xA5u << 8) | (1u << 16));
    m(M_TEX_UNIT + 0x18, (256u << 16) | 256u);
    m(0x1840, 1024u);
    draw_triangle();
    CHECK(stub.bound_tex[0] == real, "a texture at that address is the real surface");

    m(M_TEX_UNIT + 0x0C, 0);
    m(M_COLOR_A_OFFSET, 0x40000u);
    draw_triangle();
    CHECK(stub.bound_surface == real, "and the real surface is drawn to again");
    engine_down();
}

int main(int argc, char** argv)
{
    vm_base = (u8*)calloc(1, GUEST_BYTES);
    if (!vm_base) { printf("[FAIL] guest memory\n"); return 1; }
    ppu_vm_size = GUEST_BYTES;
    /* Three vertices of float4 position, so the fetch has something real to
     * read: the engine treats an unreadable ATTR0 as a failed group. */
    for (u32 i = 0; i < 3 * 4; i++) {
        u8* p = vm_base + VTX_OFFSET + i * 4;
        p[0] = 0x3F; p[1] = 0x80; p[2] = 0; p[3] = 0;    /* 1.0f big-endian */
    }

    if (argc > 1 && !strcmp(argv[1], "single")) {
        setenv("PS3RECOMP_RSX_SINGLE_PRESENT", "1", 1);
        test_single_present();
        printf("%s\n", g_failures ? "FAIL" : "PASS single present");
        return g_failures ? 1 : 0;
    }
    test_surface_set();
    test_clip_origin();
    test_nested_surfaces();
    test_depth_only_target();
    test_surface_aliasing();
    test_mrt_set();
    test_texture_cache();
    test_texture_lookup_memo();
    test_texture_sparse_rehash();
    test_compressed_volume();
    test_pipeline_key();
    test_restart_expansion();
    test_indexed_runs();
    test_indexed_draws();
    test_scissor();
    test_2d_subchannels();
    test_readback();
    test_custom_guest_mapping();
    test_polygon_offset();
    test_queued_flip_buffer();
    test_transfer_coherence();
    test_tiled_main_memory();
    test_tiled_fetches();
    test_transfer_rows();
    test_transfer_reads_fp16();
    test_main_targets_reach_guest();
    test_inline_array();
    test_depth_clear_value();
    test_antialiased_surface();
    test_surface_reuse_antialias();
    test_antialiased_wpos();
    test_depth_read_as_color();
    test_depth_snapshot_release();
    test_depth_snapshot_refilled_in_place();
    test_depth_read_as_argb_on_gpu();
    test_z16_read_as_depth16_on_gpu();
    test_full_tables_evict_the_oldest();
    test_color_read_as_float();
    test_engine_rewrite_reuploads();
    test_immediate_compositor();
    test_immediate_packed_zero_and_inline();
    test_clear_rect();
    test_feedback_per_pass();
    test_target_churn();
    test_convolution_sampler_filters();
    test_fixed_function_alpha_test();
    test_shown_lines();
    test_signed_8bit_textures();

    free(vm_base);
    printf(g_failures ? "\n%d check(s) FAILED\n" : "\nall checks passed\n",
           g_failures);
    return g_failures ? 1 : 0;
}
