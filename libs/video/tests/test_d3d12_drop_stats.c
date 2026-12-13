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
u32 cellGcmResolveLocated(int location, u32 offset)
{
    (void)location;
    if (!vm_base || (offset != 128 && (offset < 512 || offset >= 576))) no_guest("located offset");
    return offset;
}
u32 cellGcmResolveIO(u32 offset) { (void)offset; no_guest("IO offset"); return 0; }
int cellGcmOffsetIsDisplay(u32 offset) { (void)offset; no_guest("display offset"); return 0; }
u32 rsx_find_vram_upload(u32 size) { (void)size; no_guest("vram upload"); return 0; }
void rsx_reset_upload_claims(void) { no_guest("upload claims"); }
u32 gcm_io_offset_to_ea(u32 offset) { (void)offset; no_guest("IO map"); return 0; }
void vm_write32(uint32_t a, uint32_t v) { (void)a; (void)v; no_guest("memory write"); }
void ps3_ms(const char* key) { (void)key; }
unsigned long long ps3_ms_now(void) { return 0; }

static int failures, checks;
#define CHECK(v, name) do { checks++; if (!(v)) { failures++; fprintf(stderr, "FAIL %s\n", name); } \
                            else fprintf(stderr, "ok   %s\n", name); } while (0)

int main(void)
{
    /* Before the pipeline exists: both entry points drop as not_ready. */
    d3d12_draw_arrays(NULL, RSX_PRIMITIVE_TRIANGLES, 0, 3);
    d3d12_draw_indexed(NULL, RSX_PRIMITIVE_TRIANGLES, 0, 3);
    CHECK(s_d3d12_stats.calls == 2, "both draw entry points are counted");
    CHECK(s_d3d12_stats.drop[D3D12_DROP_NOT_READY] == 2, "draws before the pipeline drop as not_ready");

    /* Exercise the legacy command decoder and the CPU-expanded VP buffer.
     * Synthetic guest memory contains BE indices and one float per vertex. */
    {
        static u8 guest[1024];
        static VPSlot vb[16 * 32];
        static rsx_state st;
        vm_base = guest;
        s_d3d.vp_vb_mapped = (void*)vb;
        st.vertex_attribs[0].enabled = 1;
        st.vertex_attribs[0].type = 2;
        st.vertex_attribs[0].size = 1;
        st.vertex_attribs[0].stride = 4;
        st.vertex_attribs[0].offset = 512;
        st.index_array_offset = 128;
        st.index_array_dma = 0x10;
        for (u32 i = 0; i < 16; ++i) {
            guest[128 + i * 2 + 1] = (u8)i;
            float f = (float)i;
            u32 bits;
            memcpy(&bits, &f, 4);
            for (u32 j = 0; j < 4; ++j) guest[512 + i * 4 + j] = (u8)(bits >> (24 - j * 8));
        }
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLE_STRIP);
        CHECK(upload_strip_vp_indexed(&st, 0, 1, 0) == 0, "one-index prefix");
        CHECK(upload_strip_vp_indexed(&st, 1, 2, 0) == 3, "complete first triangle");
        CHECK(upload_strip_vp_indexed(&st, 3, 1, 0) == 3, "odd strip triangle in next batch");
        CHECK(vb[16 * 3].v[0] == 1 && vb[16 * 4].v[0] == 3 && vb[16 * 5].v[0] == 2,
              "preserve winding");
        rsx_process_method(&st, 0x1DAC, 1);
        rsx_process_method(&st, 0x1DB0, 4);
        CHECK(upload_strip_vp_indexed(&st, 4, 4, 0) == 3, "restart discards the old strip");
        CHECK(vb[16 * 6].v[0] == 5 && vb[16 * 7].v[0] == 6 && vb[16 * 8].v[0] == 7,
              "restart resets parity");
        CHECK(upload_strip_vp_indexed(&st, 10, 2, 0) == 0, "noncontiguous batch starts over");
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLE_FAN);
        CHECK(upload_strip_vp_indexed(&st, 12, 1, 1) == 0, "new BEGIN drops the prefix");
        CHECK(upload_strip_vp_indexed(&st, 13, 3, 1) == 6, "two fan triangles");
        CHECK(vb[16 * 12].v[0] == 12 && vb[16 * 13].v[0] == 14 && vb[16 * 14].v[0] == 15,
              "preserve the fan anchor");
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        st.index_array_dma = 0; /* 32-bit indices */
        for (u32 i = 0; i < 8; ++i) {
            guest[128 + i * 4 + 1] = 0;
            guest[128 + i * 4 + 3] = (u8)i;
        }
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLE_STRIP);
        rsx_process_method(&st, 0x1DB0, 2);
        CHECK(upload_strip_vp_indexed(&st, 0, 3, 0) == 0, "restart terminates a short prefix");
        CHECK(upload_strip_vp_indexed(&st, 3, 3, 0) == 3 && vb[16 * 15].v[0] == 3,
              "32-bit run after restart");
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLE_STRIP);
        rsx_process_method(&st, 0x1DAC, 0);
        CHECK(upload_strip_vp_indexed(&st, 0, 3, 0) == 3 && vb[16 * 20].v[0] == 2,
              "disabled marker is an ordinary index");
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        vm_base = NULL;
        s_d3d.vp_vb_mapped = NULL;
    }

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
    fflush(stdout);
    fprintf(stderr, "%s (%d/%d)\n", failures ? "FAILED" : "PASS", checks - failures, checks);
    return failures ? 1 : 0;
}
