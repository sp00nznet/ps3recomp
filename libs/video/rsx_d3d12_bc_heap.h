#ifndef RSX_D3D12_BC_HEAP_H
#define RSX_D3D12_BC_HEAP_H

/* Only BC sample textures. Never reuse a range within the lifetime of a
 * heap. A full/fragmented pool falls back to committed allocations. */
#define BC_HEAP_COUNT 8
#define BC_HEAP_BYTES (8ull << 20)
typedef struct {
    ID3D12Heap* heap;
    UINT64 end;
    unsigned live;
} BCHeapBlock;
static BCHeapBlock bc_heap_blocks[BC_HEAP_COUNT];
static BCHeapBlock* bc_heap_owner[VP_TEX_SLOTS];
static int bc_heap_mode = -1;
static int bc_heap_enabled(void)
{
    if (bc_heap_mode < 0) {
        const char* e = getenv("PS3RECOMP_D3D12_BC_HEAPS");
        bc_heap_mode = e && !strcmp(e, "1");
    }
    return bc_heap_mode;
}
/* The frame head waits for the GPU and retires old descriptor references.
 * Only unused slots can be evicted in vp_upload_tex_slot. */
static void bc_heap_detach(int i)
{
    BCHeapBlock* b = bc_heap_owner[i];
    if (!b)
        return;
    bc_heap_owner[i] = NULL;
    if (!--b->live) {
        b->heap->lpVtbl->Release(b->heap);
        memset(b, 0, sizeof(*b));
    }
}
static int bc_heap_place(int slot, const D3D12_RESOURCE_DESC* td, ID3D12Resource** dst)
{
    ID3D12Device* device = s_d3d.device;
    if (slot < 0 || slot >= VP_TEX_SLOTS || td->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        (td->Format != DXGI_FORMAT_BC1_UNORM && td->Format != DXGI_FORMAT_BC2_UNORM &&
         td->Format != DXGI_FORMAT_BC3_UNORM) ||
        td->DepthOrArraySize != 1 || td->SampleDesc.Count != 1 || td->Flags || bc_heap_owner[slot] ||
        *dst)
        return 0;
    D3D12_RESOURCE_ALLOCATION_INFO a = {0};
    device->lpVtbl->GetResourceAllocationInfo(device, &a, 0, 1, td);
    if (!a.SizeInBytes || a.SizeInBytes > BC_HEAP_BYTES / 2 ||
        a.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        return 0;
    BCHeapBlock *b = NULL, *freeBlock = NULL;
    UINT64 offset = 0;
    for (unsigned i = 0; i < BC_HEAP_COUNT; i++) {
        BCHeapBlock* t = &bc_heap_blocks[i];
        if (!t->heap) {
            if (!freeBlock)
                freeBlock = t;
            continue;
        }
        const UINT64 p = (t->end + a.Alignment - 1) & ~(a.Alignment - 1);
        if (p + a.SizeInBytes <= BC_HEAP_BYTES && (!b || p > offset)) {
            b = t;
            offset = p;
        }
    }
    if (!b) {
        if (!freeBlock)
            return 0;
        D3D12_HEAP_DESC h = {0};
        h.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        h.Properties.CreationNodeMask = 1;
        h.Properties.VisibleNodeMask = 1;
        h.SizeInBytes = BC_HEAP_BYTES;
        h.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        ID3D12Heap* heap = NULL;
        if (FAILED(device->lpVtbl->CreateHeap(device, &h, &IID_ID3D12Heap, (void**)&heap)))
            return 0;
        b = freeBlock;
        b->heap = heap;
    }
    ID3D12Resource* r = NULL;
    if (FAILED(device->lpVtbl->CreatePlacedResource(device, b->heap, offset, td,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                    &IID_ID3D12Resource, (void**)&r))) {
        if (!b->live) {
            b->heap->lpVtbl->Release(b->heap);
            memset(b, 0, sizeof(*b));
        }
        return 0;
    }
    *dst = r;
    b->end = offset + a.SizeInBytes;
    ++b->live;
    bc_heap_owner[slot] = b;
    D3D12_RESOURCE_BARRIER activation = {0};
    activation.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    activation.Aliasing.pResourceAfter = r;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &activation);
    return 1;
}
static void bc_heap_release_all(void)
{
    for (int i = 0; i < VP_TEX_SLOTS; i++) {
        if (bc_heap_owner[i]) {
            VPTexSlot* t = &s_d3d.vp_tex[i];
            if (t->res)
                t->res->lpVtbl->Release(t->res);
            t->res = NULL;
            bc_heap_detach(i);
        }
    }
}

#endif
