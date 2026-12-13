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

static unsigned inline_draws, inline_count;
static float position[4], color[4], outside[4];

static void inline_draw(void* ud, u32 prim, u32 first, u32 count)
{
    const rsx_state* st = (const rsx_state*)ud;
    if (prim != RSX_PRIMITIVE_TRIANGLES || first) no_guest("inline range");
    ++inline_draws;
    inline_count = count;
    VPSlot slots[16];
    read_vp_vertex(st, 1, slots);
    memcpy(position, slots[0].v, sizeof position);
    read_vp_vertex(st, 2, slots);
    memcpy(color, slots[1].v, sizeof color);
    rsx_fetch_attrib(st, 0, count, outside);
}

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

    {
        static rsx_state st;
        rsx_backend backend = {0};
        backend.draw_arrays = inline_draw;
        backend.userdata = &st;
        backend.supports_inline_arrays = 1;
        rsx_set_backend(&backend);
        rsx_process_method(&st, NV4097_SET_VERTEX_DATA_ARRAY_FORMAT, (3u << 16) | 0x12);
        rsx_process_method(&st, NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4, 0x44);
        st.vertex_data4f[0][0] = -1.0f;
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
        for (int i = 0; i < 3; ++i) {
            rsx_process_method(&st, NV4097_INLINE_ARRAY, i == 1 ? 0x40000000 : 0x3f800000);
            rsx_process_method(&st, NV4097_INLINE_ARRAY, i == 2 ? 0xff0080ff : 0);
        }
        CHECK(!inline_draws, "wait for END");
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        CHECK(inline_draws == 1 && inline_count == 3, "packed inline triangle");
        CHECK(position[0] == 2 && position[3] == 1, "ignore frequency and decode BE float");
        CHECK(color[0] == 1 && color[1] == 0 && color[2] == 128.0f / 255 && color[3] == 1,
              "packed normalized color");
        CHECK(outside[0] == -1, "no read past the stream");
        CHECK(!st.inline_stride && !st.inline_bytes, "no stale inline data");
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
        for (unsigned i = 0; i <= sizeof st.inline_data / 4; ++i)
            rsx_process_method(&st, NV4097_INLINE_ARRAY, 0);
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        CHECK(inline_draws == 1, "drop the entire oversized batch");
        rsx_process_method(&st, NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4, 0x444);
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
        for (int i = 0; i < 6; ++i) rsx_process_method(&st, NV4097_INLINE_ARRAY, 0);
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        CHECK(inline_draws == 1, "reject overlapping records");
        rsx_process_method(&st, NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4, 0x44);
        backend.supports_inline_arrays = 0;
        rsx_process_method(&st, NV4097_SET_BEGIN_END, RSX_PRIMITIVE_TRIANGLES);
        for (int i = 0; i < 6; ++i) rsx_process_method(&st, NV4097_INLINE_ARRAY, 0);
        rsx_process_method(&st, NV4097_SET_BEGIN_END, 0);
        CHECK(inline_draws == 1, "backend must opt in");
        rsx_set_backend(NULL);
    }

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
    fflush(stdout);
    fprintf(stderr, "%s (%d/%d)\n", failures ? "FAILED" : "PASS", checks - failures, checks);
    return failures ? 1 : 0;
}
