#ifndef RSX_D3D12_PIPELINE_CACHE_H
#define RSX_D3D12_PIPELINE_CACHE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#define RSX_PSO_LIMIT (64u * 1024u * 1024u)
typedef struct {
    unsigned char* p;
    size_t n;
    int failed;
} rsx_pso_bytes;
static void rsx_pso_append(rsx_pso_bytes* b, const void* p, size_t n)
{
    if (b->failed)
        return;
    if ((n && !p) || n > RSX_PSO_LIMIT || b->n > RSX_PSO_LIMIT - n) {
        b->failed = 1;
        return;
    }
    if (!n)
        return;
    void* q = realloc(b->p, b->n + n);
    if (!q) {
        b->failed = 1;
        return;
    }
    b->p = (unsigned char*)q;
    memcpy(b->p + b->n, p, n);
    b->n += n;
}
static uint64_t rsx_pso_hash(const void* p, size_t n)
{
    const unsigned char* s = (const unsigned char*)p;
    uint64_t h = UINT64_C(14695981039346656037);
    while (n--)
        h = (h ^ *s++) * UINT64_C(1099511628211);
    return h;
}
static rsx_pso_bytes rsx_pso_identity(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, const void* root,
                                      size_t root_size)
{
    rsx_pso_bytes b = {0};
    if (!root || !root_size || root_size > 65536 || d->InputLayout.NumElements > 32 ||
        (d->InputLayout.NumElements && !d->InputLayout.pInputElementDescs) ||
        d->StreamOutput.NumEntries || d->StreamOutput.NumStrides) {
        b.failed = 1;
        return b;
    }
    /* Serialize the zero-initialized guest descriptor with all addresses removed.
     * The hash selects a file. A hit requires the complete key, including root
     * signature bytes, shader binaries and semantic names. */
    D3D12_GRAPHICS_PIPELINE_STATE_DESC c;
    memcpy(&c, d, sizeof c);
    c.pRootSignature = NULL;
    c.VS.pShaderBytecode = NULL;
    c.PS.pShaderBytecode = NULL;
    c.DS.pShaderBytecode = NULL;
    c.HS.pShaderBytecode = NULL;
    c.GS.pShaderBytecode = NULL;
    c.InputLayout.pInputElementDescs = NULL;
    c.StreamOutput.pSODeclaration = NULL;
    c.StreamOutput.pBufferStrides = NULL;
    memset(&c.CachedPSO, 0, sizeof c.CachedPSO);
    rsx_pso_append(&b, &c, sizeof c);
    uint32_t rn = (uint32_t)root_size;
    rsx_pso_append(&b, &rn, sizeof rn);
    rsx_pso_append(&b, root, root_size);
    const D3D12_SHADER_BYTECODE stages[] = {d->VS, d->PS, d->DS, d->HS, d->GS};
    for (unsigned i = 0; i < 5; i++)
        rsx_pso_append(&b, stages[i].pShaderBytecode, stages[i].BytecodeLength);
    for (unsigned i = 0; i < d->InputLayout.NumElements; i++) {
        const D3D12_INPUT_ELEMENT_DESC* e = &d->InputLayout.pInputElementDescs[i];
        if (!e->SemanticName || strlen(e->SemanticName) > 255) {
            b.failed = 1;
            break;
        }
        D3D12_INPUT_ELEMENT_DESC v;
        memcpy(&v, e, sizeof v);
        v.SemanticName = NULL;
        rsx_pso_append(&b, &v, sizeof v);
        rsx_pso_append(&b, e->SemanticName, strlen(e->SemanticName) + 1);
    }
    return b;
}
typedef struct {
    uint32_t magic, version, key_size, blob_size;
    uint64_t blob_hash;
} rsx_pso_header;
static void* rsx_pso_read(const char* path, const rsx_pso_bytes* key, size_t* size)
{
    *size = 0;
    FILE* f = fopen(path, "rb");
    if (!f)
        return NULL;
    rsx_pso_header h;
    void *saved = NULL, *blob = NULL;
    if (fread(&h, 1, sizeof h, f) != sizeof h || h.magic != 0x314F5350 || h.version != 1 ||
        h.key_size != key->n || !h.blob_size || h.blob_size > RSX_PSO_LIMIT)
        goto done;
    saved = malloc(h.key_size);
    if (!saved)
        goto done;
    if (fread(saved, 1, h.key_size, f) != h.key_size || memcmp(saved, key->p, key->n))
        goto done;
    blob = malloc(h.blob_size);
    if (!blob)
        goto done;
    if (fread(blob, 1, h.blob_size, f) != h.blob_size || fgetc(f) != EOF ||
        rsx_pso_hash(blob, h.blob_size) != h.blob_hash) {
        free(blob);
        blob = NULL;
        goto done;
    }
    *size = h.blob_size;
done:
    free(saved);
    fclose(f);
    return blob;
}
static int rsx_pso_install_record(const char* path, const rsx_pso_header* header, const void* key,
                                  const void* data)
{
    char temp[MAX_PATH];
    int length = snprintf(temp, sizeof temp, "%s.%lu.%lu.tmp", path, GetCurrentProcessId(),
                          GetCurrentThreadId());
    if (length <= 0 || length >= (int)sizeof temp)
        return 0;
    FILE* file = fopen(temp, "wbx");
    if (!file)
        return 0;
    int ok = fwrite(header, 1, sizeof *header, file) == sizeof *header &&
             fwrite(key, 1, header->key_size, file) == header->key_size &&
             (!header->blob_size || fwrite(data, 1, header->blob_size, file) == header->blob_size);
    if (fclose(file))
        ok = 0;
    if (ok)
        ok = MoveFileExA(temp, path, MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok)
        DeleteFileA(temp);
    return ok;
}

static int rsx_pso_install(const char* path, const void* key, size_t key_size, const void* data,
                           size_t size)
{
    rsx_pso_header header = {0x314F5350, 1, (uint32_t)key_size, (uint32_t)size,
                             rsx_pso_hash(data, size)};
    return rsx_pso_install_record(path, &header, key, data);
}

#include <process.h>

/* Single render-thread producer. The writer owns a reference until the
 * driver's extraction and the file replacement have both finished. Count
 * in-flight work against both limits. Opaque driver storage is separate. */
#define RSX_PSO_QUEUE_BYTES (16u << 20)
#define RSX_PSO_QUEUE_COUNT 128u
#define RSX_PSO_QUIET_MS 400u
typedef struct rsx_pso_job {
    struct rsx_pso_job* next;
    ID3D12PipelineState* pipeline;
    char path[MAX_PATH];
    rsx_pso_bytes key;
} rsx_pso_job;
static struct {
    SRWLOCK lock;
    CONDITION_VARIABLE ready;
    HANDLE thread;
    int stopping;
    rsx_pso_job *head, *tail;
    size_t bytes;
    unsigned count;
    ULONGLONG after;
} rsx_writer = {SRWLOCK_INIT, CONDITION_VARIABLE_INIT};

static unsigned __stdcall rsx_pso_worker(void* arg)
{
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    AcquireSRWLockExclusive(&rsx_writer.lock);
    for (;;) {
        while (!rsx_writer.head && !rsx_writer.stopping)
            SleepConditionVariableSRW(&rsx_writer.ready, &rsx_writer.lock, INFINITE, 0);
        rsx_pso_job* job = rsx_writer.head;
        if (!job)
            break;
        ULONGLONG now = GetTickCount64();
        if (!rsx_writer.stopping && now < rsx_writer.after) {
            SleepConditionVariableSRW(&rsx_writer.ready, &rsx_writer.lock,
                                      (DWORD)(rsx_writer.after - now), 0);
            continue;
        }
        rsx_writer.head = job->next;
        if (!rsx_writer.head)
            rsx_writer.tail = NULL;
        ReleaseSRWLockExclusive(&rsx_writer.lock);

        ID3DBlob* blob = NULL;
        HRESULT hr = job->pipeline->lpVtbl->GetCachedBlob(job->pipeline, &blob);
        if (SUCCEEDED(hr) && blob) {
            size_t n = blob->lpVtbl->GetBufferSize(blob);
            void* data = blob->lpVtbl->GetBufferPointer(blob);
            if (data && n && n <= RSX_PSO_LIMIT)
                rsx_pso_install(job->path, job->key.p, job->key.n, data, n);
        }
        if (blob)
            blob->lpVtbl->Release(blob);
        job->pipeline->lpVtbl->Release(job->pipeline);
        size_t bytes = sizeof(*job) + job->key.n;
        free(job->key.p);
        free(job);
        AcquireSRWLockExclusive(&rsx_writer.lock);
        rsx_writer.bytes -= bytes;
        --rsx_writer.count;
    }
    ReleaseSRWLockExclusive(&rsx_writer.lock);
    return 0;
}

/* Called on the producer after the last draw. Bypass the idle delay and
 * join without holding the queue lock, before releasing the device. */
static void rsx_pso_drain(void)
{
    if (!rsx_writer.thread)
        return;
    AcquireSRWLockExclusive(&rsx_writer.lock);
    rsx_writer.stopping = 1;
    WakeConditionVariable(&rsx_writer.ready);
    ReleaseSRWLockExclusive(&rsx_writer.lock);
    WaitForSingleObject(rsx_writer.thread, INFINITE);
    CloseHandle(rsx_writer.thread);
    rsx_writer.thread = NULL;
    rsx_writer.stopping = 0;
}

/* Transfer the key only on success. Queue pressure skips persistence
 * without extracting a driver blob on the rendering thread. */
static int rsx_pso_enqueue(const char* path, rsx_pso_bytes* key, ID3D12PipelineState* pipeline)
{
    if (key->n > RSX_PSO_QUEUE_BYTES - sizeof(rsx_pso_job) || strlen(path) >= MAX_PATH)
        return 0;
    rsx_pso_job* job = (rsx_pso_job*)calloc(1, sizeof(*job));
    if (!job)
        return 0;
    size_t bytes = sizeof(*job) + key->n;
    strcpy(job->path, path);
    AcquireSRWLockExclusive(&rsx_writer.lock);
    if (!rsx_writer.thread)
        rsx_writer.thread = (HANDLE)_beginthreadex(NULL, 0, rsx_pso_worker, NULL, 0, NULL);
    if (!rsx_writer.thread || rsx_writer.count >= RSX_PSO_QUEUE_COUNT ||
        bytes > RSX_PSO_QUEUE_BYTES - rsx_writer.bytes) {
        ReleaseSRWLockExclusive(&rsx_writer.lock);
        free(job);
        return 0;
    }
    job->key = *key;
    key->p = NULL;
    job->pipeline = pipeline;
    pipeline->lpVtbl->AddRef(pipeline);
    if (rsx_writer.tail)
        rsx_writer.tail->next = job;
    else
        rsx_writer.head = job;
    rsx_writer.tail = job;
    rsx_writer.bytes += bytes;
    ++rsx_writer.count;
    rsx_writer.after = GetTickCount64() + RSX_PSO_QUIET_MS;
    WakeConditionVariable(&rsx_writer.ready);
    ReleaseSRWLockExclusive(&rsx_writer.lock);
    return 1;
}

static HRESULT rsx_create_guest_pipeline(ID3D12Device* device,
                                         const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, ID3DBlob* root,
                                         ID3D12PipelineState** result)
{
    const char* dir = getenv("PS3RECOMP_D3D12_PIPELINE_CACHE");
    if (!root || !dir || !*dir || desc->CachedPSO.CachedBlobSizeInBytes || desc->CachedPSO.pCachedBlob)
        return device->lpVtbl->CreateGraphicsPipelineState(device, desc, &IID_ID3D12PipelineState,
                                                           (void**)result);
    rsx_pso_bytes key =
        rsx_pso_identity(desc, root->lpVtbl->GetBufferPointer(root), root->lpVtbl->GetBufferSize(root));
    char path[MAX_PATH];
    int length = key.failed ? -1
                            : snprintf(path, sizeof path, "%s\\pso-%016llx.bin", dir,
                                       (unsigned long long)rsx_pso_hash(key.p, key.n));
    if (length <= 0 || length >= (int)sizeof path) {
        free(key.p);
        return device->lpVtbl->CreateGraphicsPipelineState(device, desc, &IID_ID3D12PipelineState,
                                                           (void**)result);
    }
    size_t n = 0;
    void* bytes = rsx_pso_read(path, &key, &n);
    if (bytes) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC cached = *desc;
        cached.CachedPSO.pCachedBlob = bytes;
        cached.CachedPSO.CachedBlobSizeInBytes = n;
        HRESULT hr = device->lpVtbl->CreateGraphicsPipelineState(
            device, &cached, &IID_ID3D12PipelineState, (void**)result);
        free(bytes);
        if (SUCCEEDED(hr)) {
            free(key.p);
            return hr;
        }
    }
    /* Retry the original descriptor if the adapter or driver changed. */
    HRESULT hr = device->lpVtbl->CreateGraphicsPipelineState(device, desc, &IID_ID3D12PipelineState,
                                                             (void**)result);
    if (SUCCEEDED(hr) && *result)
        rsx_pso_enqueue(path, &key, *result);
    free(key.p);
    return hr;
}

#endif
