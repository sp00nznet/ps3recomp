#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <windows.h>
#include <initguid.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include "../rsx_d3d12_pipeline_cache.h"

#define CHECK(call) assert(SUCCEEDED(call))
/* Exercise device rejection deterministically without relying on a specific
 * driver's behavior for malformed input. */
static unsigned attempts;
static HRESULT STDMETHODCALLTYPE reject_cached(ID3D12Device* device,
                                               const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID iid,
                                               void** result)
{
    (void)device;
    (void)iid;
    *result = NULL;
    if (++attempts == 1) {
        assert(d->CachedPSO.CachedBlobSizeInBytes);
        return E_INVALIDARG;
    }
    assert(!d->CachedPSO.CachedBlobSizeInBytes && !d->CachedPSO.pCachedBlob);
    return E_OUTOFMEMORY;
}
static ID3DBlob* compile(const char* source, const char* target)
{
    ID3DBlob* code = NULL;
    CHECK(D3DCompile(source, strlen(source), NULL, NULL, NULL, "main", target, 0, 0, &code, NULL));
    return code;
}

int main(void)
{
    char temp[MAX_PATH], dir[MAX_PATH], path[MAX_PATH];
    DWORD len = GetTempPathA(sizeof temp, temp);
    assert(len > 0 && len < sizeof temp);
    assert(GetTempFileNameA(temp, "pso", 0, dir));
    assert(DeleteFileA(dir) && CreateDirectoryA(dir, NULL));
    assert(!_putenv_s("PS3RECOMP_D3D12_PIPELINE_CACHE", dir));
    IDXGIFactory4* f = NULL;
    IDXGIAdapter* a = NULL;
    ID3D12Device* d = NULL;
    CHECK(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&f));
    CHECK(f->lpVtbl->EnumWarpAdapter(f, &IID_IDXGIAdapter, (void**)&a));
    CHECK(D3D12CreateDevice((IUnknown*)a, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&d));
    D3D12_ROOT_SIGNATURE_DESC desc = {0};
    ID3DBlob* root = NULL;
    CHECK(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &root, NULL));
    ID3D12RootSignature* sig = NULL;
    void* bytes = root->lpVtbl->GetBufferPointer(root);
    size_t size = root->lpVtbl->GetBufferSize(root);
    CHECK(d->lpVtbl->CreateRootSignature(d, 0, bytes, size, &IID_ID3D12RootSignature, (void**)&sig));
    ID3DBlob* vs =
        compile("float4 main(uint i:SV_VertexID):SV_POSITION{return float4(i,0,0,1);}", "vs_5_0");
    ID3DBlob* ps = compile("float4 main():SV_TARGET{return 1;}", "ps_5_0");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = sig;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    pd.SampleMask = UINT_MAX;
    pd.SampleDesc.Count = 1;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    rsx_pso_bytes key = rsx_pso_identity(&pd, bytes, size);
    assert(!key.failed);
    int n = snprintf(path, sizeof path, "%s\\pso-%016llx.bin", dir,
                     (unsigned long long)rsx_pso_hash(key.p, key.n));
    assert(n > 0 && n < (int)sizeof path);
    ID3D12PipelineState* pipe = NULL;
    CHECK(rsx_create_guest_pipeline(d, &pd, root, &pipe));
    assert(rsx_writer.thread);
    rsx_pso_bytes full = {NULL, RSX_PSO_QUEUE_BYTES, 0};
    assert(!rsx_pso_enqueue(path, &full, pipe));
    pipe->lpVtbl->Release(pipe);
    rsx_pso_drain();
    assert(!rsx_writer.thread && !rsx_writer.count && !rsx_writer.bytes);
    size_t blob_size;
    void* blob = rsx_pso_read(path, &key, &blob_size);
    assert(blob && blob_size);
    free(blob);
    ID3D12DeviceVtbl vtbl = {0};
    vtbl.CreateGraphicsPipelineState = reject_cached;
    ID3D12Device rejecting = {&vtbl};
    assert(rsx_create_guest_pipeline(&rejecting, &pd, root, &pipe) == E_OUTOFMEMORY && attempts == 2);
    pd.SampleMask = 0;
    rsx_pso_bytes other = rsx_pso_identity(&pd, bytes, size);
    assert(!other.failed && !rsx_pso_read(path, &other, &blob_size));
    free(other.p);
    pd.SampleMask = UINT_MAX;
    CHECK(rsx_create_guest_pipeline(d, &pd, root, &pipe));
    pipe->lpVtbl->Release(pipe);
    rsx_pso_drain();
    FILE* bad = fopen(path, "ab");
    assert(bad && fputc(1, bad) != EOF && !fclose(bad));
    assert(!rsx_pso_read(path, &key, &blob_size));
    CHECK(rsx_create_guest_pipeline(d, &pd, root, &pipe));
    pipe->lpVtbl->Release(pipe);
    rsx_pso_drain();
    blob = rsx_pso_read(path, &key, &blob_size);
    assert(blob && blob_size);
    free(blob);
    free(key.p);
    assert(DeleteFileA(path) && RemoveDirectoryA(dir));
    CHECK(d->lpVtbl->GetDeviceRemovedReason(d));
    ps->lpVtbl->Release(ps);
    vs->lpVtbl->Release(vs);
    sig->lpVtbl->Release(sig);
    root->lpVtbl->Release(root);
    d->lpVtbl->Release(d);
    a->lpVtbl->Release(a);
    f->lpVtbl->Release(f);
    puts("PASS: WARP pipeline cache, key mismatch, drain, corruption and repair");
    return 0;
}
