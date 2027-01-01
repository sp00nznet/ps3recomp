/* PS3RECOMP_VK_POST_AA=fxaa on the display image, by read-back, direct and
 * present-thread presents. A synthetic picture with a slanted edge: the filter
 * must blend pixels along the edge, leave flat areas and the game's own target
 * as they are, and do nothing without the switch. One mode per run; the CI
 * step runs them under the validation layer. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../rsx_vulkan_backend.c"
#include <assert.h>
#include <time.h>
u8* vm_base; u32 ppu_vm_size;
u32 cellGcmResolveLocated(int local, u32 offset) { (void)local; (void)offset; assert(!"no guest memory"); return 0; }
u32 cellGcmResolveIO(u32 offset) { (void)offset; assert(!"no guest IO"); return 0; }
void cellGcm_replay_display_buffers_to_engine(void) {}
static rsx_backend* s_fixture_backend;
void rsx_set_backend(rsx_backend* backend) { s_fixture_backend = backend; }
rsx_backend* rsx_get_backend(void) { return s_fixture_backend; }
static int failures, checks;
#define CHECK(v, ...) do { checks++; if (!(v)) failures++; printf((v) ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); } while (0)

enum { W = 320, H = 180 };
static u8 in[W * H * 4], out[W * H * 4], own[W * H * 4];
/* Black left of a line that moves one pixel in every four rows, white right of it. */
static int edge(int y) { return W / 2 + y / 4; }

static int shown(void)
{
    if (vk_begin()) return 0;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
    pvkCmdCopyImageToBuffer(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, s_vk.readback.buf, 1, &region);
    if (vk_submit_and_wait()) return 0;
    vk_invalidate(&s_vk.readback);
    memcpy(out, s_vk.readback.ptr, sizeof out);
    return 1;
}

int main(void)
{
    setenv("PS3RECOMP_RSX_ENGINE", "dispatch", 1);
    setenv("PS3RECOMP_VK_WINDOW", "0", 1);
    const char* aa = getenv("PS3RECOMP_VK_POST_AA");
    const int on = aa && !strcmp(aa, "fxaa");
    if (rsx_vulkan_backend_init(W, H, "post aa synthetic") != 0) { printf("SKIP: no Vulkan device\n"); return 0; }
    CHECK(s_vk.eng_active, "the register-file engine drives the backend");
    if (!s_vk.eng_active) { rsx_vulkan_backend_shutdown(); return 1; }
    CHECK(s_paa.on == on, "the filter is %s", on ? "on" : "off");
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            u8* p = in + ((size_t)y * W + x) * 4;
            p[0] = p[1] = p[2] = x < edge(y) ? 0 : 255; p[3] = 255;
        }
    const u32 rt = vk_eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, W, H, in, W * 4);
    CHECK(rt != 0, "a target with the picture");
    for (int f = 0; f < 3; f++) vk_eng_present(NULL, rt);
    vk_eng_submit_and_wait(NULL, 0);
    if (s_vpt.pt) {
        rsx_present_thread_stats st;
        for (int i = 0; i < 5000; i++) {
            rsx_present_thread_get_stats(s_vpt.pt, &st);
            if (st.presented + st.dropped + st.show_failed >= st.staged) break;
            struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL);
        }
    }
    vk_device_idle(); vk_present_wait_gpu();
    CHECK(shown(), "the display image read back");
    vk_eng_readback(NULL, rt, 0, 0, W, H, own, W * 4);
    CHECK(!memcmp(own, in, sizeof in), "the game's own target keeps its pixels");

    u32 blended = 0, flat = 0, bad = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const size_t at = ((size_t)y * W + x) * 4;
            const int away = abs(x - edge(y));
            if (away > 3) { flat++; bad += memcmp(out + at, in + at, 4) != 0; }
            else if (out[at] > 8 && out[at] < 247) blended++;
        }
    CHECK(!bad, "%u pixels away from the edge are unchanged (%u differ)", flat, bad);
    if (on) CHECK(blended > (u32)H / 2, "the edge is smoothed (%u blended pixels)", blended);
    else    CHECK(!memcmp(out, in, sizeof in), "without the switch the picture is shown as it is");
    vk_eng_release(NULL, rt);
    rsx_vulkan_backend_shutdown();
    printf("%d checks, %d failed (Vulkan post-process anti-aliasing)\n", checks, failures);
    return failures ? 1 : 0;
}
