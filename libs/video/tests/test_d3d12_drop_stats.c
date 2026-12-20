/* The legacy D3D12 path's draw-drop and flip counters, with no device: draws
 * reach the backend before its pipeline is up, with a bad vertex count and
 * without vertex-program resources, and each is counted by reason.
 * D3D12_DROP_STATS_EVERY=<n> prints the line on the nth flip; unset, nothing
 * is printed. No window, GPU, guest memory or game data.
 * python3 tools/test_d3d12_drop_stats.py */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../rsx_d3d12_backend.c"

/* The fixture has no guest: none of these may be reached on its paths. */
u8* vm_base; u32 ppu_vm_size, ppu_hle_inject_base;
static void no_guest(const char* what) { fprintf(stderr, "FAIL fixture reached guest-side %s\n", what); exit(1); }
CellGcmDisplayInfo* cellGcmGetDisplayBufferByFlipIndex(u32 index) { (void)index; no_guest("display buffers"); return NULL; }
u32 cellGcmGetCurrentDisplayBufferId(void) { no_guest("display buffer id"); return 0; }
unsigned cellGcm_flip_request_count(void) { no_guest("flip count"); return 0; }
int cellGcm_current_scanout(u32* off, u32* pitch, u32* w, u32* h) { (void)off; (void)pitch; (void)w; (void)h; no_guest("scanout"); return 0; }
u32 cellGcmResolveOffset(u32 offset) { (void)offset; no_guest("offset"); return 0; }
u32 cellGcmResolveLocated(int location, u32 offset) { (void)location; (void)offset; no_guest("located offset"); return 0; }
u32 cellGcmResolveIO(u32 offset) { (void)offset; no_guest("IO offset"); return 0; }
int cellGcmOffsetIsDisplay(u32 offset) { (void)offset; no_guest("display offset"); return 0; }
u32 rsx_find_vram_upload(u32 size) { (void)size; no_guest("vram upload"); return 0; }
void rsx_reset_upload_claims(void) { no_guest("upload claims"); }
u32 gcm_io_offset_to_ea(u32 offset) { (void)offset; no_guest("IO map"); return 0; }
void vm_write32(uint32_t a, uint32_t v) { (void)a; (void)v; no_guest("memory write"); }
void ps3_ms(const char* key) { (void)key; }
unsigned long long ps3_ms_now(void) { return 0; }

static void check_frame_texture(void);
static int failures, checks;
#define CHECK(v, name) do { checks++; if (!(v)) { failures++; fprintf(stderr, "FAIL %s\n", name); } \
                            else fprintf(stderr, "ok   %s\n", name); } while (0)

static void check_texture_changes(void)
{
    u8 bytes[8193] = {0};
#ifdef PS3RECOMP_D3D12_XXH3
    for (u32 i = 0; i < sizeof bytes; ++i) bytes[i] = (u8)(i * 43u);
    int identical = 1;
    for (u32 n = 0; n <= 8192; ++n)
        if (tex_csum(bytes + 1, n) != XXH3_64bits(bytes + 1, n)) identical = 0;
    CHECK(identical, "dispatched XXH3 matches the baseline at all lengths");
    memset(bytes, 0, sizeof bytes);
#endif
    const u64 before = tex_csum(bytes, 8192);
    bytes[5] = 1;  /* skipped by the old 8-byte step */
    CHECK(tex_csum(bytes, 8192) != before, "an edit between samples changes the key");
    bytes[5] = 0;
    const u64 odd = tex_csum(bytes + 1, 8191);
    bytes[8191] = 1;
    CHECK(tex_csum(bytes + 1, 8191) != odd, "an unaligned final byte changes the key");
    rsx_tex_layout tl;
    VPTexSlot c = {0};
    c.off = 1; c.w = 128;
    rsx_texture_layout_pitched(0xa1, c.w, 64, 0, &tl);
    c.csum = vp_tex_hash(bytes + c.off, &tl, c.w);
    CHECK(vp_tex_unchanged(&c, bytes, &tl), "unchanged resolved source hits");
    bytes[6] ^= 1;
    CHECK(!vp_tex_unchanged(&c, bytes, &tl), "same offset, edited source misses");
    bytes[6] ^= 1;
    c.cube = 1;
    CHECK(!vp_tex_unchanged(&c, bytes, &tl), "one face cannot validate a cube");
    rsx_texture_layout_pitched(0xa1, 3, 2, 16, &tl);
    CHECK(vp_tex_span(&tl, 3, 0xffffffed) && !vp_tex_span(&tl, 3, 0xffffffee),
          "end at the guest boundary without wrapping");
    u64 two_rows = vp_tex_hash(bytes, &tl, 3);
    bytes[8] = 1;
    CHECK(vp_tex_hash(bytes, &tl, 3) == two_rows, "ignore padding");
    bytes[18] = 1;
    CHECK(vp_tex_hash(bytes, &tl, 3) != two_rows, "include the last pitched texel");
    tl.row_bytes = 0x80000000u; tl.rows = 3;
    CHECK(!vp_tex_span(&tl, 3, 1), "reject a wrapped source span");
    rsx_texture_layout_pitched(0x87, 5, 5, 256, &tl);
    CHECK(vp_tex_hash(bytes, &tl, 5) == tex_csum(bytes, 64), "four BC2 blocks");
    rsx_texture_layout_pitched(0x85, 8, 4, 128, &tl);
    CHECK(vp_tex_hash(bytes, &tl, 8) == tex_csum(bytes, 128), "packed swizzled data");
    rsx_texture_layout_pitched(0xa2, 3, 1, 16, &tl);
    two_rows = vp_tex_hash(bytes, &tl, 3);
    bytes[6] ^= 1;
    CHECK(vp_tex_hash(bytes, &tl, 3) == two_rows, "16-bit source, 32-bit decode");
}

int main(void)
{
    check_texture_changes();
    /* Before the pipeline exists: both entry points drop as not_ready. */
    d3d12_draw_arrays(NULL, RSX_PRIMITIVE_TRIANGLES, 0, 3);
    d3d12_draw_indexed(NULL, RSX_PRIMITIVE_TRIANGLES, 0, 3);
    CHECK(s_d3d12_stats.calls == 2, "both draw entry points are counted");
    CHECK(s_d3d12_stats.drop[D3D12_DROP_NOT_READY] == 2, "draws before the pipeline drop as not_ready");

    /* A pipeline but an empty or oversized draw: bad_count. */
    static u8 mapped[64];
    s_d3d.pipeline_ready = 1; s_d3d.vb_mapped = mapped;
    d3d12_draw_arrays(NULL, RSX_PRIMITIVE_TRIANGLES, 0, 0);
    d3d12_draw_indexed(NULL, RSX_PRIMITIVE_TRIANGLES, 0, MAX_VERTICES + 1);
    CHECK(s_d3d12_stats.drop[D3D12_DROP_BAD_COUNT] == 2, "empty and oversized draws drop as bad_count");

    /* An indexed draw without vertex-program resources: no_vp_resources. */
    d3d12_draw_indexed(NULL, RSX_PRIMITIVE_TRIANGLES, 0, 3);
    CHECK(s_d3d12_stats.drop[D3D12_DROP_NO_VP_RESOURCES] == 1, "indexed draw without VP resources is counted");
    CHECK(s_d3d12_stats.calls == 5, "every call is counted once");
    s_d3d.pipeline_ready = 0; s_d3d.vb_mapped = NULL;

    /* The report: the driver checks stdout for the line (or its absence). */
    s_d3d12_stats.flips = 1;
    d3d12_print_stats();
    check_frame_texture();
    fflush(stdout);
    fprintf(stderr, "%s (%d/%d)\n", failures ? "FAILED" : "PASS", checks - failures, checks);
    return failures ? 1 : 0;
}

static void check_frame_texture(void)
{
    const u32 off = 0x10000;
    u32 collision = off + 1;
    while (frame_texture_bucket(collision) != frame_texture_bucket(off)) ++collision;
    FrameTextures index = {0};
    VPTexSlot* c = &s_d3d.vp_tex[255];
    c->res = (ID3D12Resource*)c; /* sentinel, never dereferenced */
    c->key = off; c->off = off + 64;
    c->w = 16; c->h = 8; c->fmt = 0xa1; c->pitch = 32; c->used = 0;
    c->requested_mips = 1;
    frame_texture_pin(&index, s_d3d.vp_tex, 255);
    CHECK(off != collision && frame_texture_bucket(collision) == frame_texture_bucket(off), "offsets collide");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, collision, 16, 8, 0xa1, 0, 1, 32) < 0, "collision misses");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 8, 0xa1, 0, 1, 32) == 255, "raw bound key hits");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 8, 0xa1, 0, 1, 16) < 0, "pitch differs");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 8, 0xa1, 0, 2, 32) < 0, "levels differ");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 8, 0xa1, 1, 1, 32) < 0, "cube differs");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 8, 0xa2, 0, 1, 32) < 0, "format differs");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 8, 8, 0xa1, 0, 1, 32) < 0, "width differs");
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 4, 0xa1, 0, 1, 32) < 0, "height differs");
    c->used = 0;
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 8, 0xa1, 0, 1, 32) < 0, "new frame misses");
    c->used = 1; c->res = NULL;
    CHECK(frame_texture_find(&index, s_d3d.vp_tex, off, 16, 8, 0xa1, 0, 1, 32) < 0, "released slot misses");
    memset(c, 0, sizeof *c);
}
