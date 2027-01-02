/* The Vulkan backend's rectangle clears (rsx_draw_backend.clear_color_rect,
 * clear_depth_stencil_rect): a clear limited to part of a target leaves the
 * rest as it was, on its own and inside an open draw batch. So does color_copy.
 * Twisted Metal's split screen blanks the two corners its two views leave
 * free, each under a scissor; cleared whole, both views were black.
 * No device is a failure: CI supplies lavapipe. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../rsx_vulkan_backend.c"
#include "../rsx_draw_engine.c"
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
#define W 16u
#define H 8u

/* Columns [0, split) hold `left`, the others `right` (R,G,B,A). */
static int color_halves(u32 t, u32 split, const u8 left[4], const u8 right[4])
{
    u8 px[W * H * 4];
    memset(px, 0x55, sizeof px);
    vk_eng_readback(NULL, t, 0, 0, W, H, px, W * 4u);
    for (u32 i = 0; i < W * H; i++)
        if (memcmp(px + i * 4, i % W < split ? left : right, 4)) return 0;
    return 1;
}

/* Depth and stencil per column as above. */
static int depth_halves(u32 t, u32 split, float zl, u8 sl, float zr, u8 sr)
{
    static float z[W * H];
    if (vk_eng_depth_readback(NULL, t, 0, 0, W, H, z, W * 4u)) return 0;
    vk_buffer st; memset(&st, 0, sizeof st);
    vk_create_host_buffer(&st, W * H, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    vk_begin();
    VkBufferImageCopy c = { .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
    pvkCmdCopyImageToBuffer(s_vk.cmd, s_eobj[t].im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &c);
    vk_submit_and_wait();
    vk_invalidate(&st);
    int ok = 1;
    for (u32 i = 0; i < W * H; i++)
        ok &= z[i] == (i % W < split ? zl : zr) && ((const u8*)st.ptr)[i] == (i % W < split ? sl : sr);
    vk_destroy_buffer(&st);
    return ok;
}

static void run(const char* batch)
{
    static const float red[4] = { 1, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 };
    static const u8 r8[4] = { 255, 0, 0, 255 }, g8[4] = { 0, 255, 0, 255 };
    setenv("VK_DRAW_BATCH", batch, 1);
    vk_eb_release();
    CHECK(vk_eb_on() == (*batch == '1'), "VK_DRAW_BATCH=%s", batch);
    const u32 c = vk_eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, W, H, NULL, 0);
    const u32 f = vk_eng_color_target_create(NULL, RSX_BE_FMT_R16G16B16A16F, W, H, NULL, 0);
    const u32 z = vk_eng_depth_target_create(NULL, W, H);
    const rsx_draw_backend* be = &s_vk_engine_backend;
    CHECK(c && f && z && be->clear_color_rect && be->clear_depth_stencil_rect, "targets and both calls");
    if (!c || !f || !z || !be->clear_color_rect || !be->clear_depth_stencil_rect) return;

    /* One view's half, then the clear of the other half. */
    be->clear_color(NULL, c, red);
    be->clear_depth_stencil(NULL, z, RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL, 0.25f, 7);
    be->clear_color_rect(NULL, c, green, W / 2, 0, W / 2, H);
    be->clear_depth_stencil_rect(NULL, z, RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL, 0.75f, 11, W / 2, 0, W / 2, H);
    CHECK(!vk_eb_active() || s_eb_pending == 4u, "recorded without a wait (%u waiting)", s_eb_pending);
    CHECK(color_halves(c, W / 2, r8, g8), "a colour clear of the right half keeps the left half");
    CHECK(depth_halves(z, W / 2, 0.25f, 7, 0.75f, 11), "so does one of depth and stencil");

    /* Depth alone leaves the stencil; a rectangle past the edge ends there,
     * and one that starts past it does nothing. */
    be->clear_depth_stencil_rect(NULL, z, RSX_BE_CLEAR_DEPTH, 0.5f, 99, 0, 0, W / 2, H * 4);
    be->clear_depth_stencil_rect(NULL, z, RSX_BE_CLEAR_DEPTH, 0.0f, 99, W, 0, 4, H);
    CHECK(depth_halves(z, W / 2, 0.5f, 7, 0.75f, 11), "a depth-only clear keeps the stencil and the other half");

    be->clear_color_rect(NULL, c, red, 0, 0, 1, 1);
    be->clear_color(NULL, c, green);
    CHECK(color_halves(c, W, g8, g8), "a whole clear after a rectangle covers the target");

    /* A rectangle of another target, and not of one in another format. */
    const u32 part = vk_eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, W / 2, H, NULL, 0);
    be->clear_color(NULL, part, red);
    be->clear_color(NULL, c, green);
    be->color_copy(NULL, c, 0, 0, part, 0, 0, W / 2, H);
    be->clear_color(NULL, part, green);
    be->color_copy(NULL, c, W / 2, 0, f, 0, 0, W / 2, H);
    be->color_copy(NULL, c, W / 2 + 1, 0, part, 0, 0, W / 2, H);     /* past the edge */
    CHECK(color_halves(c, W / 2, r8, g8), "a copy between targets, in order with the clears around it");
    vk_eng_release(NULL, part);

    /* A half-float target: 1.0 is 0x3C00. */
    u16 px[W * H * 4];
    be->clear_color(NULL, f, red);
    be->clear_color_rect(NULL, f, green, 0, 0, W, H / 2);
    vk_eng_readback(NULL, f, 0, 0, W, H, px, W * 8u);
    CHECK(px[0] == 0 && px[1] == 0x3C00 && px[W * H * 4 - 4] == 0x3C00 && px[W * H * 4 - 3] == 0,
          "a half-float target: the upper half only");

    vk_eng_release(NULL, c); vk_eng_release(NULL, f); vk_eng_release(NULL, z);
}

int main(void)
{
    setenv("PS3RECOMP_RSX_ENGINE", "dispatch", 1);
    setenv("PS3RECOMP_VK_GUEST_PROGRAMS", "1", 1);
    setenv("PS3RECOMP_VK_WINDOW", "0", 1);
    vm_base = calloc(1, 1u << 20); ppu_vm_size = 1u << 20;
    if (!vm_base || rsx_vulkan_backend_init(W, H, "rect clears") != 0) return 1;
    CHECK(s_vk.eng_active && s_g.on, "engine and translator available");
    if (!failures) { run("0"); run("1"); }
    rsx_vulkan_backend_shutdown(); free(vm_base);
    printf("%u checks, %u failed (Vulkan rectangle clears)\n", checks, failures);
    return failures ? 1 : 0;
}
