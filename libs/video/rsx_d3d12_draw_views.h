/* Optional frame-local SRV staging. Only CPU descriptors are shared.
 * Each draw still owns its shader-visible window until the fence passes. */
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

/* Return zero to let the caller write a descriptor directly, including
 * when all entries are occupied. Never wrap a live source slot. */
static int draw_view_write(DrawViews* c, ID3D12Device* dev, ID3D12Resource* res,
                           const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                           D3D12_CPU_DESCRIPTOR_HANDLE dst, UINT inc)
{
    if (!c->active || c->pending == DRAW_SRV_STRIDE) return 0;
    const uint64_t ptr = (uintptr_t)res;
    unsigned h = (unsigned)((ptr >> 4) ^ (ptr >> 32));
    const unsigned char* bytes = (const unsigned char*)desc;
    for (unsigned i = 0; i < sizeof *desc; ++i) h = (h ^ bytes[i]) * 16777619u;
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
    c->dst[c->pending] = dst;
    c->src[c->pending++] = src;
    return 1;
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
