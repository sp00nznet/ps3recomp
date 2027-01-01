/* What the Vulkan backend copies on the GPU inside an open draw batch.
 * A depth target of awkward depths (0, 1, subnormals, values one ulp off a
 * 24-bit or 16-bit rounding tie, a spread of ordinary ones) read as A8R8G8B8 or
 * DEPTH16 must hold, byte for byte, what the store through guest memory and the
 * texture decode give, and its crossbar view must be the uploaded texture's.
 * Conversions and colour snapshots recorded into one batch keep their order:
 * each holds its target as it was then, not as later work left it.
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
#define W 64u
#define H 32u

static float bits(u32 b) { float f; memcpy(&f, &b, sizeof f); return f; }

/* The copies are only ever sampled; the test also copies them out. */
static PFN_vkCreateImage create_image;
static VKAPI_ATTR VkResult VKAPI_CALL create_readable(VkDevice d, const VkImageCreateInfo* i,
                                                      const VkAllocationCallbacks* al, VkImage* out)
{
    VkImageCreateInfo c = *i;
    c.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return create_image(d, &c, al, out);
}

/* One more operation of the open batch, or a submission of its own. */
static void begin_op(void) { if (!s_eb_pending) vk_begin(); vk_cmd_after_everything(s_vk.cmd); }
static void end_op(void) { if (vk_eb_active()) s_eb_pending++; else vk_submit_and_wait(); }

static void put_depth(u32 depth, vk_buffer* from)
{
    begin_op();
    VkBufferImageCopy c = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
    pvkCmdCopyBufferToImage(s_vk.cmd, from->buf, s_eobj[depth].im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_barrier_image(s_eobj[depth].im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    end_op();
}

static void put_color(u32 color, float r, float g)
{
    begin_op();
    VkClearColorValue v = { .float32 = { r, g, 0, 1 } };
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_eobj[color].im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &range);
    vk_barrier_image(s_eobj[color].im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    end_op();
}

static void texels(u32 handle, u32 w, u32 bpp, void* out)
{
    vk_buffer st; memset(&st, 0, sizeof st);
    vk_create_host_buffer(&st, W * H * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    vk_begin();                                 /* finishes an open batch first */
    VkBufferImageCopy c = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, H, 1 } };
    pvkCmdCopyImageToBuffer(s_vk.cmd, s_eobj[handle].im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &c);
    vk_submit_and_wait();
    vk_invalidate(&st);
    memcpy(out, st.ptr, (size_t)w * H * bpp);
    vk_destroy_buffer(&st);
}

/* The store through guest memory: eng_zdepth_to_guest's bytes, decoded. */
static void through_guest(const float* d, u32 w, int d16, u8* out)
{
    static u8 mem[W * H * 4];
    for (u32 y = 0; y < H; y++) for (u32 x = 0; x < w; x++) {
        double v = d[y * W + x];
        v = v > 0.0 ? v < 1.0 ? v : 1.0 : 0.0;
        u8* p = mem + (y * w + x) * (d16 ? 2u : 4u);
        if (d16) { const u32 z = (u32)(v * 65535.0 + 0.5); p[0] = (u8)(z >> 8); p[1] = (u8)z; }
        else { const u32 z = (u32)(v * 16777215.0 + 0.5); p[0] = (u8)(z >> 16); p[1] = (u8)(z >> 8); p[2] = (u8)z; p[3] = 0; }
    }
    rsx_tex_layout tl;
    rsx_texture_layout(d16 ? 0xB2 : 0xA5, w, H, &tl);
    rsx_texture_decode(out, w * (d16 ? 2u : 4u), mem, w, H, &tl, 0);
}

static u32 wrong(const u8* got, const u8* want, const float* d, u32 w, u32 bpp)
{
    u32 bad = 0;
    for (u32 i = 0; i < w * H; i++)
        if (memcmp(got + i * bpp, want + i * bpp, bpp) && bad++ < 4)
            printf("  texel %u,%u depth %a\n", i % w, i / w, d[i / w * W + i % w]);
    return bad;
}

static void run(const char* batch, const float* a, const float* b)
{
    static u8 got[W * H * 4], want[W * H * 4];
    setenv("VK_DRAW_BATCH", batch, 1);
    vk_eb_release();
    CHECK(vk_eb_on() == (*batch == '1'), "VK_DRAW_BATCH=%s", batch);
    vk_buffer da, db; memset(&da, 0, sizeof da); memset(&db, 0, sizeof db);
    vk_create_host_buffer(&da, W * H * 4u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); memcpy(da.ptr, a, W * H * 4u);
    vk_create_host_buffer(&db, W * H * 4u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); memcpy(db.ptr, b, W * H * 4u);
    const u32 depth = vk_eng_depth_target_create(NULL, W, H);
    const u32 color = vk_eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, W, H, NULL, 0);
    CHECK(depth && color, "targets");

    /* Two depths and two colours in turn, each read before the next is written. */
    put_depth(depth, &da);
    put_color(color, 1, 0);
    const u32 argb = vk_eng_depth_as_color(NULL, depth, W, H, RSX_TEX_FMT_A8R8G8B8);
    const u32 d16 = vk_eng_depth_as_color(NULL, depth, W, H, RSX_TEX_FMT_DEPTH16);
    const u32 red = vk_eng_color_snapshot(NULL, color);
    put_depth(depth, &db);
    put_color(color, 0, 1);
    const u32 odd = vk_eng_depth_as_color(NULL, depth, W - 3u, H, RSX_TEX_FMT_DEPTH16);
    const u32 green = vk_eng_color_snapshot(NULL, color);
    CHECK(argb && d16 && odd && red && green, "three conversions and two snapshots");
    CHECK(!vk_eb_active() || s_eb_pending >= 9u, "recorded without a wait (%u waiting)", s_eb_pending);
    if (!argb || !d16 || !odd || !red || !green) return;

    texels(argb, W, 4, got); through_guest(a, W, 0, want);
    CHECK(!wrong(got, want, a, W, 4), "A8R8G8B8: every texel is the decode of the Z24S8 bytes");
    texels(d16, W, 2, got); through_guest(a, W, 1, want);
    CHECK(!wrong(got, want, a, W, 2), "DEPTH16: every texel is the decode of the Z16 bytes");
    texels(odd, W - 3u, 2, got); through_guest(b, W - 3u, 1, want);
    CHECK(!wrong(got, want, b, W - 3u, 2), "DEPTH16 of an odd width, after the depth changed");
    texels(red, W, 4, got);
    CHECK(got[0] == 255 && got[1] == 0, "the first snapshot holds the first colour");
    texels(green, W, 4, got);
    CHECK(got[0] == 0 && got[1] == 255, "the second one the second");

    CHECK(!vk_eng_depth_as_color(NULL, depth, W + 1, H, RSX_TEX_FMT_DEPTH16), "wider than the depth target: refused");
    CHECK(!vk_eng_depth_as_color(NULL, depth, W, H, 0x86), "a format it does not make: refused");
    const u32 view = vk_eng_surface_view(NULL, d16, 0xAAE4, 0xB2);
    const u32 tex = vk_eng_texture_create(NULL, RSX_BE_FMT_R16, W, H, 1, 1, 0xAAE4, 0xB2);
    CHECK(view && tex && s_eobj[view].fmt == s_eobj[tex].fmt, "a view of DEPTH16 has the uploaded texture's format");

    const u32 all[] = { tex, green, red, odd, d16, argb, color, depth };   /* views go with their surface */
    for (u32 i = 0; i < sizeof all / sizeof all[0]; i++) vk_eng_release(NULL, all[i]);
    vk_eng_submit_and_wait(NULL, 0);
    u32 left = 0;
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) left += s_eobj[i].kind != VK_ENG_FREE;
    CHECK(left == 0, "everything released (%u left)", left);
    vk_destroy_buffer(&da); vk_destroy_buffer(&db);
}

int main(void)
{
    setenv("PS3RECOMP_RSX_ENGINE", "dispatch", 1);
    setenv("PS3RECOMP_VK_GUEST_PROGRAMS", "1", 1);
    setenv("PS3RECOMP_VK_WINDOW", "0", 1);
    vm_base = calloc(1, 1u << 20); ppu_vm_size = 1u << 20;
    if (!vm_base || rsx_vulkan_backend_init(W, H, "depth as colour") != 0) return 1;
    CHECK(s_vk.eng_active && s_g.on, "engine and translator available");
    if (failures) return 1;
    create_image = pvkCreateImage; pvkCreateImage = create_readable;

    static float a[W * H], b[W * H];
    const float edges[] = { 0.0f, 1.0f, bits(0x00800000u), bits(0x00000001u), bits(0x3F7FFFFFu), 0.5f,
                            1.0f / 16777215.0f, 0.5f / 16777215.0f, bits(0x33000000u), bits(0x33000001u),
                            0.25f, 0.75f, 0.999999f, 1e-7f, 3e-8f, 0.501953125f };
    u32 seed = 12345u;
    for (u32 i = 0; i < W * H; i++) {
        seed = seed * 1664525u + 1013904223u;
        a[i] = i < sizeof edges / sizeof edges[0] ? edges[i]
             : (i & 1u) ? (float)(seed >> 8) / 16777216.0f : bits(0x30000000u + (seed >> 7) % 0x0F000000u);
        b[W * H - 1u - i] = a[i];
    }
    /* Ties of both roundings, k + 0.5, with the floats either side of each. */
    for (u32 i = 0; i < 63; i++) {
        const int tie16 = i % 2u;
        const float t = tie16 ? (float)((double)(i * 1021u + 3u) + 0.5) / 65535.0f
                              : (float)((double)(i * 262139u + 7u) + 0.5) / 16777215.0f;
        u32 tb; memcpy(&tb, &t, 4);
        a[W * (H - 1) + i] = t; a[W * (H - 2) + i] = bits(tb - 1u); a[W * (H - 3) + i] = bits(tb + 1u);
    }

    run("0", a, b);
    run("1", a, b);
    rsx_vulkan_backend_shutdown(); free(vm_base);
    printf("%u checks, %u failed (Vulkan depth as colour)\n", checks, failures);
    return failures ? 1 : 0;
}
