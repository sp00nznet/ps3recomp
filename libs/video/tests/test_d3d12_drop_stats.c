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

static unsigned writes;
static D3D12_CPU_DESCRIPTOR_HANDLE* STDMETHODCALLTYPE heap_start(
    ID3D12DescriptorHeap* heap, D3D12_CPU_DESCRIPTOR_HANDLE* out)
{
    (void)heap;
    out->ptr = 4096;
    return out;
}

static void STDMETHODCALLTYPE create_view(ID3D12Device* device, ID3D12Resource* res,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    (void)device; (void)res; (void)desc; (void)dst;
    ++writes;
}
/* These CPU-only fixtures must never issue a fenced guest write. */
void spu_lockline_lock(void) { abort(); }
void spu_lockline_unlock(void) { abort(); }
int spu_coh_is_reserved(uint32_t addr) { (void)addr; abort(); }
void spu_coh_notify_write(uint32_t addr) { (void)addr; abort(); }

/* The fixture has no guest: none of these may be reached on its paths. */
u8* vm_base; u32 ppu_vm_size, ppu_hle_inject_base;
static void no_guest(const char* what) { fprintf(stderr, "FAIL fixture reached guest-side %s\n", what); exit(1); }
CellGcmDisplayInfo* cellGcmGetDisplayBufferByFlipIndex(u32 index) { (void)index; no_guest("display buffers"); return NULL; }
u32 cellGcmGetCurrentDisplayBufferId(void) { no_guest("display buffer id"); return 0; }
unsigned cellGcm_flip_request_count(void) { no_guest("flip count"); return 0; }
static u32 scanout_w, scanout_h;
int cellGcm_current_scanout(u32* off, u32* pitch, u32* w, u32* h)
{
    if (!scanout_w) no_guest("scanout");
    *off = 0; *pitch = scanout_w * 4; *w = scanout_w; *h = scanout_h;
    return 1;
}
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

static UINT created_levels;
static HRESULT STDMETHODCALLTYPE create_texture(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap,
    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
    const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out)
{
    (void)device; (void)heap; (void)flags; (void)state; (void)clear; (void)iid; (void)out;
    created_levels = desc->MipLevels;
    return E_OUTOFMEMORY;   /* the upload stops here, so no command list is needed */
}
static ULONG STDMETHODCALLTYPE release_texture(ID3D12Resource* res) { (void)res; return 0; }

/* A cached BC1 chain whose smaller levels are no longer readable. */
static void check_mip_fallback(void)
{
    static ID3D12DeviceVtbl dv;
    static ID3D12ResourceVtbl rv;
    ID3D12Device device = { &dv };
    ID3D12Resource old = { &rv };
    dv.CreateCommittedResource = create_texture;
    rv.Release = release_texture;
    /* 64x128 BC1: level zero fills the second page, the other levels follow it. */
    vm_base = VirtualAlloc(NULL, 3 * 4096, MEM_RESERVE, PAGE_READWRITE);
    if (!vm_base || !VirtualAlloc(vm_base + 4096, 4096, MEM_COMMIT, PAGE_READWRITE)) exit(1);
    s_d3d.device = &device;
    s_d3d.srv_heap = (ID3D12DescriptorHeap*)&device;
    VPTexSlot* t = &s_d3d.vp_tex[0];
    t->res = &old; t->off = t->key = 4096; t->w = 64; t->h = 128; t->fmt = 0x86;
    t->requested_mips = 8; t->chain_bytes = 5472;
    vp_upload_tex_slot(4096, 64, 128, 0x86, 0, 8, 0);
    CHECK(created_levels == 1 && !t->res, "an unreadable chain is replaced by level zero");
    if (!VirtualAlloc(vm_base + 8192, 4096, MEM_COMMIT, PAGE_READWRITE)) exit(1);
    vp_upload_tex_slot(4096, 64, 128, 0x86, 0, 8, 0);
    CHECK(created_levels == 8, "a readable chain keeps every level");
    memset(t, 0, sizeof *t);
    VirtualFree(vm_base, 0, MEM_RELEASE);
    vm_base = NULL;
    s_d3d.device = NULL;
    s_d3d.srv_heap = NULL;
}

/* A frame without draws shows the title's own display buffer. It can be larger
 * than the window, and a copy past the back buffer's edge loses the device. */
static u8 shown[2 * 256];
static UINT copied_w, copied_h;
static HRESULT STDMETHODCALLTYPE map_shown(ID3D12Resource* res, UINT sub, const D3D12_RANGE* range, void** out)
{ (void)res; (void)sub; (void)range; *out = shown; return S_OK; }
static void STDMETHODCALLTYPE unmap_shown(ID3D12Resource* res, UINT sub, const D3D12_RANGE* range)
{ (void)res; (void)sub; (void)range; }
static HRESULT STDMETHODCALLTYPE create_shown(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap,
    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
    const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out)
{
    static ID3D12ResourceVtbl rv;
    static ID3D12Resource res = { &rv };
    (void)device; (void)heap; (void)flags; (void)state; (void)clear; (void)iid;
    if (desc->Width > sizeof shown) return E_OUTOFMEMORY;
    rv.Map = map_shown; rv.Unmap = unmap_shown;
    *out = &res;
    return S_OK;
}
static void STDMETHODCALLTYPE ignore_barrier(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RESOURCE_BARRIER* b)
{ (void)list; (void)n; (void)b; }
static void STDMETHODCALLTYPE note_copy(ID3D12GraphicsCommandList* list, const D3D12_TEXTURE_COPY_LOCATION* dst,
    UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box)
{
    (void)list; (void)dst; (void)x; (void)y; (void)z; (void)box;
    copied_w = src->PlacedFootprint.Footprint.Width;
    copied_h = src->PlacedFootprint.Footprint.Height;
}
static void check_scanout_size(void)
{
    static ID3D12DeviceVtbl dv;
    static ID3D12GraphicsCommandListVtbl lv;
    ID3D12Device device = { &dv };
    ID3D12GraphicsCommandList list = { &lv };
    static u8 guest[4 * 8 * 4];                        /* 8x4 pixels, A,R,G,B */
    for (u32 i = 0; i < 32; ++i) { guest[i * 4 + 1] = (u8)(i + 1); guest[i * 4 + 3] = (u8)(i + 101); }
    dv.CreateCommittedResource = create_shown;
    lv.ResourceBarrier = ignore_barrier;
    lv.CopyTextureRegion = note_copy;
    s_d3d.device = &device; s_d3d.cmd_list = &list;
    s_d3d.width = 4; s_d3d.height = 2;
    scanout_w = 8; scanout_h = 4;
    vm_base = (u8*)((uintptr_t)guest - 0xC0000000u);   /* RSX local memory */
    scanout_auto_present(0);
    CHECK(copied_w == 4 && copied_h == 2, "a display buffer larger than the window is copied at the window's size");
    CHECK(shown[0] == 1 && shown[4] == 3 && shown[256 + 12 + 2] == 101 + 2 * 8 + 6, "and shows the whole picture");
    vm_base = NULL; scanout_w = scanout_h = 0;
    s_d3d.device = NULL; s_d3d.cmd_list = NULL;
    s_d3d.width = s_d3d.height = 0;
}

int main(void)
{
    check_texture_changes();
    check_mip_fallback();
    check_scanout_size();
    record_surface_copy(32, 32, 128, 16, 4);
    record_surface_copy(32, 512, 128, 33, 4);
    if (s_copy_count) return 1;
    record_surface_copy(32, 512, 128, 16, 4);
    record_surface_copy(96, 576, 128, 16, 4);
    if (s_copy_count != 1 || s_copies[0].width != 32) return 1;
    s_copy_count = 0;
    {
        OffRT* rt = &s_d3d.off_rt[0];
        rt->res = (ID3D12Resource*)rt; /* sentinel, never dereferenced */
        rt->off = 512; rt->w = 32; rt->h = 4; rt->used = 1;
        rt->dxgi = DXGI_FORMAT_R8G8B8A8_UNORM;
        s_d3d.rt_rtv_heap = s_d3d.srv_heap = (ID3D12DescriptorHeap*)rt;
        CHECK(copy_dst_get(512, 32, 4) == 0, "copy into a target of the same size");
        CHECK(copy_dst_get(512, 16, 4) < 0 && rt->res, "no copy replaces a target in use");
        memset(rt, 0, sizeof *rt);
        s_d3d.rt_rtv_heap = s_d3d.srv_heap = NULL;
    }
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

    {
        static rsx_state st;
        st.primitive_type = RSX_PRIMITIVE_TRIANGLES;
        st.vp_ucode_bytes = 48;
        st.transform_program_start = 1;
        st.vp_ucode[28] = 1; /* END in the first selected instruction */
        u8* code = st.vp_ucode + 16;
        VPVSEntry* e = &s_d3d.vp_vs[1];
        s_d3d.vp_vs_n = 2;
        e->hash = vp_hash_ucode(code, 16);
        e->vs = (ID3DBlob*)e;
        vp_remember(&st, code, 32, 16, 1);
        CHECK(vp_previous(&st, code, 32) == 1, "repeat the previous lookup");
        st.vp_ucode[32] ^= 1;
        CHECK(vp_previous(&st, code, 32) == 1, "ignore unrelated bytes after END");
        code[0] ^= 1;
        CHECK(vp_previous(&st, code, 32) < 0, "in-place instruction edit");
        code[0] ^= 1;
        CHECK(vp_previous(&st, code, 16) < 0, "available length changed");
        st.transform_branch_bits = 1;
        CHECK(vp_previous(&st, code, 32) < 0, "branch bits changed");
        st.transform_branch_bits = 0;
        st.primitive_type = RSX_PRIMITIVE_POINTS;
        CHECK(vp_previous(&st, code, 32) < 0, "point variants bypass reuse");
        st.primitive_type = RSX_PRIMITIVE_TRIANGLES;
        e->hash ^= 1;
        CHECK(vp_previous(&st, code, 32) < 0, "slot key changed");
        e->hash ^= 1;
        e->vs = (ID3DBlob*)&st;
        CHECK(vp_previous(&st, code, 32) < 0, "replaced blob");
        e->vs = NULL;
        s_d3d.vp_vs_n = 0;
        CHECK(vp_previous(&st, code, 32) < 0, "evicted slot");
    }

    /* An indexed draw without vertex-program resources: no_vp_resources. */
    d3d12_draw_indexed(NULL, RSX_PRIMITIVE_TRIANGLES, 0, 3);
    CHECK(s_d3d12_stats.drop[D3D12_DROP_NO_VP_RESOURCES] == 1, "indexed draw without VP resources is counted");
    /* Repeated null SRVs in a draw window. */
    {
        static ID3D12DeviceVtbl dv;
        static ID3D12DescriptorHeapVtbl hv;
        ID3D12Device device = { &dv };
        ID3D12DescriptorHeap heap = { &hv };
        dv.CreateShaderResourceView = create_view;
        hv.GetCPUDescriptorHandleForHeapStart = heap_start;
        s_d3d.device = &device;
        s_d3d.srv_heap = &heap;
        s_d3d.srv_inc = 32;
        const UINT m = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
        const u32 slot = SRV_HEAP_SIZE - 1;
        srv_write(slot, NULL, f, m);
        srv_write(slot, NULL, f, m);
        CHECK(writes == 1, "repeat null reuses the last draw slot");
        srv_write(DRAW_SRV_BASE, NULL, f, m);
        CHECK(writes == 2, "other draw slot is independent");
        srv_write(slot, (ID3D12Resource*)&device, f, m);
        srv_write(slot, NULL, f, m);
        CHECK(writes == 4, "a real view invalidates the null");
        srv_write_ex(slot, NULL, f, m, 1);
        srv_write(slot, NULL, f, m);
        srv_write(slot, NULL, DXGI_FORMAT_R8_UNORM, m);
        srv_write(slot, NULL, f, m);
        srv_write(slot, NULL, f, m ^ 1);
        srv_write(slot, NULL, f, m);
        CHECK(writes == 10, "dimension, format and mapping invalidate");
        srv_write(0, NULL, f, m);
        srv_write(0, NULL, f, m);
        CHECK(writes == 12, "no reuse outside draw slots");
        s_d3d.device = NULL;
        s_d3d.srv_heap = NULL;
    }

    CHECK(s_d3d12_stats.calls == 5, "every call is counted once");
    s_d3d.pipeline_ready = 0; s_d3d.vb_mapped = NULL;

    /* Depth-only clears are ordered records, not frame boundaries. Exercise
     * the actual append path, including the first record beyond the old cap. */
#if defined(PS3RECOMP_D3D12_LARGE_DRAW_BUFFER) && PS3RECOMP_D3D12_LARGE_DRAW_BUFFER
    const u32 limit = 8192;
#else
    const u32 limit = 2048;
#endif
    for (u32 i = 0; i < 3879; ++i)
        d3d12_clear(NULL, 1, 0, 0.5f, (u8)i);
    CHECK(s_d3d.draw_count == (limit < 3879 ? limit : 3879), "ordered clears share the record budget");
    CHECK(s_d3d.draws[s_d3d.draw_count - 1].clear_s == (u8)(s_d3d.draw_count - 1),
          "the last retained record is intact");
    d3d12_count_record(3);
    CHECK(s_d3d12_stats.drop[D3D12_DROP_RECORDS_FULL] == (limit == 2048),
          "the next emitted draw sees the correct remaining capacity");
    for (u32 i = s_d3d.draw_count; i < limit; ++i)
        d3d12_clear(NULL, 1, 0, 0.5f, 9);
    d3d12_clear(NULL, 1, 0, 0.5f, 10);
    CHECK(s_d3d.draw_count == limit && s_d3d.draw_count == MAX_DRAWS,
          "the next clear never overruns the configured limit");
    CHECK(SRV_HEAP_SIZE == DRAW_SRV_BASE + limit * 16, "all draw SRV windows fit");
    fprintf(stderr, "draw capacity %u, record bytes %zu, SRVs %u, constant bytes %llu\n",
            limit, sizeof(s_d3d.draws), (unsigned)SRV_HEAP_SIZE,
            2ull * limit * (VP_CB_STRIDE + VP_FPCB_STRIDE));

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
