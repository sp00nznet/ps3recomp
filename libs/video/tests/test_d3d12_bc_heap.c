
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <windows.h>
#include <initguid.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <stdlib.h>
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define VP_TEX_SLOTS 256
typedef struct {
    ID3D12Resource* res;
} VPTexSlot;
static struct {
    ID3D12Device* device;
    ID3D12GraphicsCommandList* cmd_list;
    VPTexSlot vp_tex[VP_TEX_SLOTS];
    unsigned frame_count;
} s_d3d;

#define OK(x)                                                                                          \
    do {                                                                                               \
        HRESULT hr = (x);                                                                              \
        if (FAILED(hr)) {                                                                              \
            printf("line %d HRESULT=%08X\n", __LINE__, (unsigned)hr);                                  \
            exit(1);                                                                                   \
        }                                                                                              \
    } while (0)
#include "../rsx_d3d12_bc_heap.h"
static ID3D12Resource* buffer(D3D12_HEAP_TYPE t, UINT64 size, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES h = {0};
    h.Type = t;
    D3D12_RESOURCE_DESC b = {0};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = size;
    b.Height = 1;
    b.DepthOrArraySize = 1;
    b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    OK(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &h, 0, &b, state, NULL,
                                                     &IID_ID3D12Resource, (void**)&r));
    return r;
}
int main(void)
{
    IDXGIFactory4* f = NULL;
    IDXGIAdapter* a = NULL;
    ID3D12Device* d = NULL;
    OK(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&f));
    OK(f->lpVtbl->EnumWarpAdapter(f, &IID_IDXGIAdapter, (void**)&a));
    OK(D3D12CreateDevice((IUnknown*)a, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&d));
    s_d3d.device = d;
    ID3D12CommandQueue* q = NULL;
    ID3D12CommandAllocator* pool = NULL;
    ID3D12GraphicsCommandList* cl = NULL;
    ID3D12Fence* fence = NULL;
    D3D12_COMMAND_QUEUE_DESC cq = {0};
    OK(d->lpVtbl->CreateCommandQueue(d, &cq, &IID_ID3D12CommandQueue, (void**)&q));
    OK(d->lpVtbl->CreateCommandAllocator(d, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
                                         (void**)&pool));
    OK(d->lpVtbl->CreateCommandList(d, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, pool, NULL,
                                    &IID_ID3D12GraphicsCommandList, (void**)&cl));
    OK(d->lpVtbl->CreateFence(d, 0, 0, &IID_ID3D12Fence, (void**)&fence));
    s_d3d.cmd_list = cl;
    const unsigned step = 1u << 20;
    ID3D12Resource* up = buffer(D3D12_HEAP_TYPE_UPLOAD, step * 64, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* down = buffer(D3D12_HEAP_TYPE_READBACK, step * 64, D3D12_RESOURCE_STATE_COPY_DEST);
    unsigned char* ptr = NULL;
    D3D12_RANGE no = {0, 0};
    OK(up->lpVtbl->Map(up, 0, &no, (void**)&ptr));
    for (unsigned i = 0; i < 64; ++i)
        memset(ptr + (size_t)i * step, i + 1, step);
    up->lpVtbl->Unmap(up, 0, NULL);
    D3D12_RESOURCE_DESC t = {0};
    t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    t.Width = t.Height = 1024;
    t.DepthOrArraySize = 1;
    t.MipLevels = 1;
    t.SampleDesc.Count = 1;
    t.Format = DXGI_FORMAT_BC3_UNORM;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot = {0};
    UINT rows = 0;
    UINT64 rowlen = 0, sz = 0;
    d->lpVtbl->GetCopyableFootprints(d, &t, 0, 1, 0, &foot, &rows, &rowlen, &sz);
    assert(rowlen * rows == step && sz <= step && foot.Footprint.RowPitch == rowlen);
    unsigned tot = 0;
    for (int pass = 0; pass < 3; ++pass) {
        if (pass) {
            OK(pool->lpVtbl->Reset(pool));
            OK(cl->lpVtbl->Reset(cl, pool, NULL));
        }
        ID3D12Resource* skipped = NULL;
        D3D12_RESOURCE_DESC excluded = t;
        excluded.DepthOrArraySize = 6;
        assert(!bc_heap_place(0, &excluded, &skipped));
        unsigned count = 0;
        for (; count <= 64; count++) {
            ID3D12Resource** r = &s_d3d.vp_tex[count].res;
            if (!bc_heap_place(count, &t, r)) {
                assert(!*r && !bc_heap_owner[count]);
                break;
            }
            assert(*r && bc_heap_owner[count] && count < 64);
            D3D12_TEXTURE_COPY_LOCATION a = {0}, b = {0};
            a.pResource = up;
            a.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            a.PlacedFootprint = foot;
            a.PlacedFootprint.Offset = (UINT64)step * count;
            b.pResource = *r;
            b.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cl->lpVtbl->CopyTextureRegion(cl, &b, 0, 0, 0, &a, NULL);
        }
        assert(count >= 32 && count <= 64);
        for (unsigned i = 0; i < count; i++) {
            ID3D12Resource* r = s_d3d.vp_tex[i].res;
            D3D12_RESOURCE_BARRIER bar = {0};
            bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bar.Transition.pResource = r;
            bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cl->lpVtbl->ResourceBarrier(cl, 1, &bar);
            D3D12_TEXTURE_COPY_LOCATION a = {0}, b = {0};
            a.pResource = down;
            a.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            a.PlacedFootprint = foot;
            a.PlacedFootprint.Offset = (UINT64)step * i;
            b.pResource = r;
            b.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cl->lpVtbl->CopyTextureRegion(cl, &a, 0, 0, 0, &b, NULL);
        }
        OK(cl->lpVtbl->Close(cl));
        ID3D12CommandList* list = (ID3D12CommandList*)cl;
        q->lpVtbl->ExecuteCommandLists(q, 1, &list);
        OK(q->lpVtbl->Signal(q, fence, pass + 1));
        HANDLE h = CreateEventA(NULL, FALSE, FALSE, NULL);
        OK(fence->lpVtbl->SetEventOnCompletion(fence, pass + 1, h));
        assert(WaitForSingleObject(h, 30000) == WAIT_OBJECT_0);
        CloseHandle(h);
        OK(d->lpVtbl->GetDeviceRemovedReason(d));
        OK(down->lpVtbl->Map(down, 0, NULL, (void**)&ptr));
        for (unsigned i = 0; i < count; i++)
            for (unsigned z = 0; z < step; z++)
                assert(ptr[(size_t)step * i + z] == i + 1);
        down->lpVtbl->Unmap(down, 0, &no);
        tot += count;
        for (unsigned i = 0; i < count; i += 2) {
            ID3D12Resource* r = s_d3d.vp_tex[i].res;
            r->lpVtbl->Release(r);
            s_d3d.vp_tex[i].res = NULL;
            bc_heap_detach(i);
        }
        bc_heap_release_all();
        for (int k = 0; k < VP_TEX_SLOTS; k++)
            assert(!bc_heap_owner[k]);
        for (int i = 0; i < BC_HEAP_COUNT; i++)
            assert(!bc_heap_blocks[i].heap && !bc_heap_blocks[i].live);
    }
    printf("read back %u MiB\n", tot);
    down->lpVtbl->Release(down);
    up->lpVtbl->Release(up);
    fence->lpVtbl->Release(fence);
    cl->lpVtbl->Release(cl);
    pool->lpVtbl->Release(pool);
    q->lpVtbl->Release(q);
    d->lpVtbl->Release(d);
    a->lpVtbl->Release(a);
    f->lpVtbl->Release(f);
    return 0;
}
