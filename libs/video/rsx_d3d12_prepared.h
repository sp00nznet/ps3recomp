/* One draw's prepass result. References survive cache eviction until the
 * frame wait. No entry, including a failed capture, crosses a frame. */
#ifndef RSX_D3D12_PREPARED_H
#define RSX_D3D12_PREPARED_H

typedef struct PreparedKey {
    ID3DBlob* vs;
    int slot, targets;
    u32 vs_hash, generation, offset, blend, format, ctrl, cmask, cull, cube, unnorm;
    u64 depth;
    u32 dimensions[16][3];
} PreparedKey;

typedef struct PreparedDraw {
    PreparedKey key;
    ID3D12PipelineState* pso;
    u8* code;
    u32 size, capacity;
} PreparedDraw;

static PreparedDraw* prepared_draws;
static u32 prepared_count;
static int prepared_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* value = getenv("PS3RECOMP_D3D12_PREPARED_PSO");
        enabled = value && strcmp(value, "1") == 0;
    }
    return enabled;
}

static PreparedDraw* prepared_at(u32 draw, int capture)
{
    if (!prepared_enabled() || draw >= MAX_DRAWS) return NULL;
    if (!prepared_draws && capture)
        prepared_draws = (PreparedDraw*)calloc(MAX_DRAWS, sizeof(*prepared_draws));
    if (!prepared_draws) return NULL;
    if (capture && prepared_count <= draw) prepared_count = draw + 1;
    return draw < prepared_count ? &prepared_draws[draw] : NULL;
}

static void prepared_release(int shutdown)
{
    for (u32 i = 0; i < prepared_count; ++i) {
        PreparedDraw* p = &prepared_draws[i];
        if (p->pso) {
            p->pso->lpVtbl->Release(p->pso);
            p->key.vs->lpVtbl->Release(p->key.vs);
            p->pso = NULL;
        }
        p->size = 0;
    }
    prepared_count = 0;
    if (shutdown && prepared_draws) {
        for (u32 i = 0; i < MAX_DRAWS; ++i) free(prepared_draws[i].code);
        free(prepared_draws);
        prepared_draws = NULL;
    }
}

/* Recheck the mapping before comparing the old span. The new program
 * may be shorter, or a following page may no longer be accessible. */
static u32 prepared_readable(const u8* code, u32 limit)
{
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery(code, &info, sizeof info) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_EXECUTE))) return 0;
    SIZE_T span = info.RegionSize - ((uintptr_t)code - (uintptr_t)info.BaseAddress);
    return span < limit ? (u32)span : limit;
}

static int prepared_matches(const PreparedDraw* p, const PreparedKey* key,
                            const u8* code, u32 available)
{
    if (!p || !p->pso || !p->size || p->size > available) return 0;
    const PreparedKey* k = &p->key;
    return k->vs == key->vs && k->slot == key->slot && k->targets == key->targets &&
        k->vs_hash == key->vs_hash && k->generation == key->generation &&
        k->offset == key->offset && k->blend == key->blend && k->format == key->format &&
        k->ctrl == key->ctrl && k->cmask == key->cmask && k->cull == key->cull &&
        k->cube == key->cube && k->depth == key->depth && k->unnorm == key->unnorm &&
        (!k->unnorm || !memcmp(k->dimensions, key->dimensions, sizeof k->dimensions)) &&
        !memcmp(p->code, code, p->size);
}

static int prepared_snapshot(PreparedDraw* p, const PreparedKey* key, const u8* src, u32 size)
{
    if (!p || p->pso || !size || size > 65536 || (u64)key->offset + size > 0x100000000ull)
        return 0;
    if (size > p->capacity) {
        u8* copy = (u8*)realloc(p->code, size);
        if (!copy) return 0;
        p->code = copy;
        p->capacity = size;
    }
    memcpy(p->code, src, size);
    if (rsx_fp_program_size(p->code, size) != size) return 0;
    p->size = size;
    p->key = *key;
    return 1;
}

static ID3D12PipelineState* prepared_keep(PreparedDraw* p, ID3D12PipelineState* pipeline)
{
    if (p && pipeline && p->size && !p->pso) {
        pipeline->lpVtbl->AddRef(pipeline);
        p->key.vs->lpVtbl->AddRef(p->key.vs);
        p->pso = pipeline;
    }
    return pipeline;
}
#endif
