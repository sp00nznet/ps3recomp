/* Exercise the production cache, including descriptor contents, lifetime
 * and fallback. CPU handles here index two disjoint arrays. */
#include <windows.h>
#include <d3d12.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define DRAW_SRV_STRIDE 16
#include "../rsx_d3d12_draw_views.h"

enum { STEP = 32, BASE = 65536 };
static DrawViews cache;
static unsigned source[DRAW_VIEW_LIMIT], visible[32];
static unsigned created, simple, general, refs, fail_heap;
static ID3D12DescriptorHeap heap;

static HRESULT STDMETHODCALLTYPE make_heap(ID3D12Device* dev, const D3D12_DESCRIPTOR_HEAP_DESC* hd,
                                           REFIID iid, void** out)
{
    (void)dev; (void)iid;
    assert(!hd->Flags && hd->NumDescriptors == DRAW_VIEW_LIMIT);
    if (fail_heap) return E_OUTOFMEMORY;
    *out = &heap;
    return S_OK;
}

static D3D12_CPU_DESCRIPTOR_HANDLE* STDMETHODCALLTYPE first(ID3D12DescriptorHeap* h,
                                                            D3D12_CPU_DESCRIPTOR_HANDLE* out)
{
    assert(h == &heap);
    out->ptr = BASE;
    return out;
}

static ULONG STDMETHODCALLTYPE retain(ID3D12Resource* r) { (void)r; return ++refs; }
static ULONG STDMETHODCALLTYPE drop(ID3D12Resource* r) { (void)r; assert(refs); return --refs; }

static void STDMETHODCALLTYPE create(ID3D12Device* dev, ID3D12Resource* r,
                                     const D3D12_SHADER_RESOURCE_VIEW_DESC* d,
                                     D3D12_CPU_DESCRIPTOR_HANDLE dst)
{
    (void)dev; (void)r; (void)d;
    assert(dst.ptr >= BASE && (dst.ptr - BASE) / STEP < DRAW_VIEW_LIMIT);
    source[(dst.ptr - BASE) / STEP] = ++created;
}

static void STDMETHODCALLTYPE copy_simple(ID3D12Device* dev, UINT n,
    D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    (void)dev;
    assert(type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ++simple;
    for (UINT i = 0; i < n; ++i)
        visible[dst.ptr / STEP + i] = source[(src.ptr - BASE) / STEP + i];
}

static void STDMETHODCALLTYPE copy_general(ID3D12Device* dev, UINT nd,
    const D3D12_CPU_DESCRIPTOR_HANDLE* dst, const UINT* dn, UINT ns,
    const D3D12_CPU_DESCRIPTOR_HANDLE* src, const UINT* sn, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    (void)dev;
    assert(nd == ns && !dn && !sn && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ++general;
    for (UINT i = 0; i < nd; ++i)
        visible[dst[i].ptr / STEP] = source[(src[i].ptr - BASE) / STEP];
}

int main(void)
{
    static ID3D12DeviceVtbl dv;
    static ID3D12DescriptorHeapVtbl hv;
    static ID3D12ResourceVtbl rv;
    ID3D12Device dev = { &dv };
    ID3D12Resource a = { &rv }, b = { &rv };
    dv.CreateDescriptorHeap = make_heap;
    dv.CreateShaderResourceView = create;
    dv.CopyDescriptorsSimple = copy_simple;
    dv.CopyDescriptors = copy_general;
    hv.GetCPUDescriptorHandleForHeapStart = first;
    heap.lpVtbl = &hv;
    rv.AddRef = retain;
    rv.Release = drop;
    D3D12_SHADER_RESOURCE_VIEW_DESC d = {0};
    d.Format = DXGI_FORMAT_R8_UNORM;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {0};
#define WRITE(idx, r) (dst.ptr = (idx) * STEP, draw_view_write(&cache, &dev, r, &d, dst, STEP))
    fail_heap = 1;
    draw_views_begin(&cache, &dev);
    assert(!WRITE(0, &a));
    draw_views_retire(&cache);
    fail_heap = 0;
    draw_views_begin(&cache, &dev);
    assert(WRITE(0, &a) && WRITE(1, &b));
    draw_views_finish(&cache, &dev, STEP);
    assert(simple == 1 && visible[0] == 1 && visible[1] == 2 && refs == 2);
    draw_views_begin(&cache, &dev);
    assert(WRITE(2, &a) && WRITE(3, &a));
    draw_views_finish(&cache, &dev, STEP);
    assert(general == 1 && visible[2] == 1 && visible[3] == 1 && created == 2);
    draw_views_begin(&cache, &dev);
    assert(WRITE(4, &a) && WRITE(6, &b));
    draw_views_finish(&cache, &dev, STEP);
    assert(general == 2 && !visible[5] && visible[6] == 2);
    draw_views_begin(&cache, &dev);
    d.Texture2D.MipLevels++;
    assert(WRITE(7, &a));
    d.Shader4ComponentMapping ^= 1;
    assert(WRITE(8, &a));
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    assert(WRITE(9, &a) && WRITE(10, NULL));
    draw_views_finish(&cache, &dev, STEP);
    assert(simple == 2 && created == 6 && refs == 5);
    for (unsigned i = 6; i < DRAW_VIEW_LIMIT; ++i) {
        d.TextureCube.MostDetailedMip = i;
        draw_views_begin(&cache, &dev);
        assert(WRITE(11, &b));
        draw_views_finish(&cache, &dev, STEP);
    }
    draw_views_begin(&cache, &dev);
    assert(WRITE(12, &b));
    ++d.TextureCube.MostDetailedMip;
    assert(!WRITE(13, &b));
    draw_views_finish(&cache, &dev, STEP);
    assert(created == DRAW_VIEW_LIMIT && visible[12] == DRAW_VIEW_LIMIT);
    draw_views_retire(&cache);
    assert(!refs && !cache.count);
    draw_views_begin(&cache, &dev);
    assert(WRITE(14, &b));
    draw_views_finish(&cache, &dev, STEP);
    assert(visible[14] == DRAW_VIEW_LIMIT + 1);
    draw_views_retire(&cache);
    assert(!refs);
    /* Reuse across gaps, including a deliberate polynomial collision:
     * 1*33+34 == 2*33+1. Neither direct writes nor pending nulls may
     * alias even when the staged IDs happen to compare equal. */
    DrawTable tables[256] = {0};
    cache.active = 1;
    cache.pending = 2;
    cache.table[1] = 1;
    cache.table[2] = 34;
    assert(draw_table_source(tables, &cache, 0) == 0 && cache.pending == 2);
    cache.direct = 1;
    assert(draw_table_source(tables, &cache, 1) == 1 && cache.pending == 2);
    cache.direct = 0;
    assert(draw_table_source(tables, &cache, 2) == 0 && !cache.pending);
    cache.pending = 2;
    cache.table[1] = 2;
    cache.table[2] = 1;
    assert(draw_table_source(tables, &cache, 3) == 3 && cache.pending == 2);
    assert(draw_table_source(tables, &cache, 4) == 3 && !cache.pending);
    memset(tables, 0, sizeof tables);
    cache.pending = 2;
    assert(draw_table_source(tables, &cache, 5) == 5 && cache.pending == 2);
    puts("PASS draw views, references, contiguous and scattered copies, full heap and retirement");
    return 0;
}
