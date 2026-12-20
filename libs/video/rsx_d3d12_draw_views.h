/* Frame-local SRV staging. A fully resolved table can refer to an
 * earlier shader-visible window until the frame fence passes. */
#ifndef RSX_D3D12_DRAW_VIEWS_H
#define RSX_D3D12_DRAW_VIEWS_H

enum { DRAW_VIEW_LIMIT = 4096, DRAW_VIEW_BUCKETS = 8192 };

typedef struct {
    ID3D12Resource* resource;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc;
} DrawView;

typedef struct {
    ID3D12DescriptorHeap* heap;
    D3D12_CPU_DESCRIPTOR_HANDLE first;
    DrawView views[DRAW_VIEW_LIMIT];
    unsigned buckets[DRAW_VIEW_BUCKETS], count;
    D3D12_CPU_DESCRIPTOR_HANDLE dst[DRAW_SRV_STRIDE], src[DRAW_SRV_STRIDE];
#ifdef PS3RECOMP_D3D12_VIEW_HINTS
    unsigned previous[DRAW_SRV_STRIDE];
#endif
    /* A zero is an already resident canonical null, never a missing
     * descriptor. Positive values are immutable CPU slot IDs plus one. */
    unsigned short table[DRAW_SRV_STRIDE];
    int direct;
    unsigned pending;
    int active, unavailable;
} DrawViews;

static void draw_views_begin(DrawViews* c, ID3D12Device* dev)
{
    if (c->unavailable) return;
    if (!c->heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = DRAW_VIEW_LIMIT;
        if (FAILED(dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap,
                                                     (void**)&c->heap))) {
            c->unavailable = 1;
            return;
        }
        c->heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(c->heap, &c->first);
    }
    memset(c->table, 0, sizeof c->table);
    c->direct = 0;
    c->active = 1;
}

static int draw_views_contiguous(const DrawViews* c, UINT inc)
{
    for (unsigned i = 1; i < c->pending; ++i)
        if (c->src[i].ptr != c->src[i - 1].ptr + inc ||
            c->dst[i].ptr != c->dst[i - 1].ptr + inc)
            return 0;
    return c->pending != 0;
}

/* Only defer writes from the one-pass t0..t15 loop. Each destination
 * appears at most once. A gap or repeated source needs the general copy. */
static void draw_views_finish(DrawViews* c, ID3D12Device* dev, UINT inc)
{
    c->active = 0;
    if (!c->pending) return;
    if (draw_views_contiguous(c, inc))
        dev->lpVtbl->CopyDescriptorsSimple(dev, c->pending, c->dst[0], c->src[0],
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    else
        dev->lpVtbl->CopyDescriptors(dev, c->pending, c->dst, NULL, c->pending, c->src, NULL,
                                     D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    c->pending = 0;
}

/* Return the one-based pinned CPU view ID, or zero for a direct write, including
 * when all entries are occupied. Never wrap a live source slot. */
static int draw_view_write(DrawViews* c, ID3D12Device* dev, ID3D12Resource* res,
                           const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                           D3D12_CPU_DESCRIPTOR_HANDLE dst, UINT inc)
{
    if (!c->active || c->pending == DRAW_SRV_STRIDE) return 0;
#ifdef PS3RECOMP_D3D12_VIEW_HINTS
    /* A hint indexes a retained CPU view, never a shader-visible slot.
     * Still compare the whole descriptor and issue the normal copy. */
    unsigned hint = c->previous[c->pending];
    if (hint && hint <= c->count) {
        const DrawView* prior = &c->views[hint - 1];
        if (prior->resource == res && !memcmp(&prior->desc, desc, sizeof *desc)) {
            D3D12_CPU_DESCRIPTOR_HANDLE handle = c->first;
            handle.ptr += (SIZE_T)(hint - 1) * inc;
            c->dst[c->pending] = dst;
            c->src[c->pending++] = handle;
            return (int)hint;
        }
    }
#endif
    const uint64_t ptr = (uintptr_t)res;
    unsigned h = (unsigned)((ptr >> 4) ^ (ptr >> 32));
    /* Only a bucket hint. The common fields distinguish remapped views
     * without walking the descriptor union byte by byte. Keep the complete
     * descriptor comparison below for all dimensions and mip ranges. */
    h ^= (unsigned)desc->Format * 33u + (unsigned)desc->ViewDimension;
    h ^= desc->Shader4ComponentMapping * 65537u;
    h = (h ^ (h >> 16)) * 2654435761u;
    h ^= h >> 16;
    unsigned b = h & (DRAW_VIEW_BUCKETS - 1);
    while (c->buckets[b]) {
        const DrawView* v = &c->views[c->buckets[b] - 1];
        if (v->resource == res && !memcmp(&v->desc, desc, sizeof *desc)) break;
        b = (b + 1) & (DRAW_VIEW_BUCKETS - 1);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE src = c->first;
    if (!c->buckets[b]) {
        if (c->count == DRAW_VIEW_LIMIT) return 0;
        DrawView* v = &c->views[c->count];
        v->resource = res;
        if (res) res->lpVtbl->AddRef(res);
        memcpy(&v->desc, desc, sizeof *desc);
        src.ptr += (SIZE_T)c->count * inc;
        c->buckets[b] = ++c->count;
        dev->lpVtbl->CreateShaderResourceView(dev, res, desc, src);
    } else {
        src.ptr += (SIZE_T)(c->buckets[b] - 1) * inc;
    }
#ifdef PS3RECOMP_D3D12_VIEW_HINTS
    c->previous[c->pending] = c->buckets[b];
#endif
    c->dst[c->pending] = dst;
    c->src[c->pending++] = src;
    return (int)c->buckets[b];
}

typedef struct {
    unsigned short table[DRAW_SRV_STRIDE];
    unsigned source;
} DrawTable;

/* Start a zeroed directory each frame. A miss falls through to the
 * ordinary copy. Never publish a destination with direct writes or a
 * pending null: skipping the latter would invalidate the null bitmap. */
static unsigned draw_table_source(DrawTable* directory, DrawViews* c, unsigned draw)
{
    if (!c->active || c->direct || !c->pending) return draw;
    unsigned hash = 0;
    for (unsigned i = 0; i < DRAW_SRV_STRIDE; ++i)
        hash = hash * 33u + c->table[i];
    DrawTable* entry = &directory[(hash * 2654435761u) >> 24];
    if (entry->source && !memcmp(entry->table, c->table, sizeof c->table)) {
        c->pending = 0;
        return entry->source - 1;
    }
    memcpy(entry->table, c->table, sizeof c->table);
    entry->source = draw + 1;
    return draw;
}

/* Called after the existing wait for the previous frame. Strong references
 * prevent address reuse from aliasing a different resource within a frame. */
static void draw_views_retire(DrawViews* c)
{
    if (c->count) {
        for (unsigned i = 0; i < c->count; ++i) {
            ID3D12Resource* r = c->views[i].resource;
            if (r) r->lpVtbl->Release(r);
        }
        memset(c->buckets, 0, sizeof c->buckets);
        c->count = 0;
    }
    c->pending = 0;
    c->active = c->unavailable = 0;
}
#endif
