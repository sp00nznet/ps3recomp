#ifndef RSX_D3D12_PULL_UPLOAD_H
#define RSX_D3D12_PULL_UPLOAD_H
/* The GPU reads only this draw's immutable upload snapshot. The existing CPU
 * index remap decides which vertex is snapshotted, and when it is reused. */
typedef struct {
    u32 desc[16][4];
    float defaults[16][4];
} PullMeta;
typedef struct {
    u32 off, stride, bytes, dst, local;
    uintptr_t origin;
} PullGroup;
typedef struct {
    PullMeta meta;
    PullGroup group[16];
    u32 groups, stride;
} PullPlan;
static u32 pull_width(u32 type, u32 count)
{
    return type == 6                               ? 4
           : (type == 1 || type == 3 || type == 5) ? 2 * count
           : (type == 4 || type == 7)              ? count
                                                   : 4 * count;
}
static void pull_decode(const PullMeta *m, const u8 *src, u32 vi, float out[16][4])
{
    for (u32 a = 0; a < 16; a++) {
        const u32 *d = m->desc[a];
        float *v = out[a];
        memcpy(v, m->defaults[a], 16);
        if (!d[3])
            continue;
        const u8 *p = src + (u64)vi * d[1] + d[0];
        u32 t = d[2] & 15, n = d[2] >> 4;
        v[0] = v[1] = v[2] = 0;
        v[3] = 1;
        if (t == 6) {
            u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
            int x = w & 2047, y = (w >> 11) & 2047, z = w >> 22;
            if (x & 1024)
                x -= 2048;
            if (y & 1024)
                y -= 2048;
            if (z & 512)
                z -= 1024;
            v[0] = (float)x / 1023.0f;
            v[1] = (float)y / 1023.0f;
            v[2] = (float)z / 511.0f;
            continue;
        }
        for (u32 k = 0; k < n; k++) {
            if (t == 2)
                v[k] = rsx_rd_bef(p + 4 * k);
            else if (t == 3)
                v[k] = rsx_rd_half_be(p + 2 * k);
            else if (t == 4)
                v[k] = p[k] / 255.0f;
            else if (t == 7)
                v[k] = (float)p[k];
            else {
                s16 s = (s16)((p[2 * k] << 8) | p[2 * k + 1]);
                v[k] = t == 1 ? (float)s / 32767.0f : (float)s;
            }
        }
    }
}

static int pull_readable(const u8 *p, u64 n)
{
    if (!n || n > UINT32_MAX) return 0;
#ifdef PS3RECOMP_D3D12_FLAT_GUEST
    /* Port contract: the entire flat 32-bit arena is readable, including
     * demand-backed pages, for the lifetime of the renderer. Never define
     * this for a sparse or guarded guest. Keep address/IO translation and
     * wrap checks in the planner. */
    extern u8 *vm_base;
    if (vm_base && (uintptr_t)p >= (uintptr_t)vm_base) {
        u64 off = (uintptr_t)p - (uintptr_t)vm_base;
        if (off < 0x100000000ull && n <= 0x100000000ull - off) return 1;
    }
    return 0;
#else
    return prepared_readable(p, (u32)n) == n;
#endif
}
static int pull_plan_for_range(const rsx_state *st, u32 first, u32 count, PullPlan *plan, int strip)
{
    extern u8 *vm_base;
    extern u32 cellGcmResolveLocated(int, u32);
    memset(plan, 0, sizeof(*plan));
    if (!st || !vm_base || !count)
        return 0;
    const int short_index = ((st->index_array_dma >> 4) & 15) == 1;
    u32 iw = short_index ? 2 : 4;
    u64 ia = (u64)st->index_array_offset + (u64)first * iw, ie = ia + (u64)count * iw;
    if ((u64)first + count > UINT32_MAX / iw || ie > 0x100000000ull)
        return 0;
    int ilocal = (st->index_array_dma & 15) == 0;
    u32 ip = cellGcmResolveLocated(ilocal, (u32)ia), last = cellGcmResolveLocated(ilocal, (u32)(ie - 1));
    if (ip == UINT32_MAX || last == UINT32_MAX || (u64)ip + ie - ia - 1 != last ||
        (u64)cellGcmResolveLocated(ilocal, st->index_array_offset) + (u64)first * iw != ip ||
        !pull_readable(vm_base + ip, ie - ia))
        return 0;
    if (!ilocal)
        for (u64 at = (ia + 0x100000ull) & ~0xfffffull; at < ie; at += 0x100000ull)
            if ((u64)cellGcmResolveLocated(0, (u32)at) != (u64)ip + at - ia)
                return 0;
    const u8 *indices = vm_base + ip;
    u32 lo = UINT32_MAX, hi = 0;
    for (u32 k = 0; k < count; k++) {
        const u8 *x = indices + (u64)k * iw;
        u32 v = ((u32)x[0] << 8) | x[1];
        if (!short_index)
            v = (v << 16) | ((u32)x[2] << 8) | x[3];
        if (strip && st->restart_enabled && v == st->restart_index)
            continue;
        if (v >= 1u << 20)
            return 0;
        if (v < lo)
            lo = v;
        if (v > hi)
            hi = v;
    }
    if (lo == UINT32_MAX)
        return 0;
    memcpy(plan->meta.defaults, st->vertex_data4f, sizeof plan->meta.defaults);
    /* Sort arrays into interleaved source groups. Each group is copied once per
     * newly remapped vertex, preserving existing repeated-index snapshots. */
    u32 order[16], n = 0;
    for (u32 a = 0; a < 16; a++) {
        const rsx_vertex_attrib *v = &st->vertex_attribs[a];
        if (!v->enabled || !v->stride)
            continue;
        if (v->type < 1 || v->type > 7 ||
            !(v->frequency == 0 || (v->frequency == 1 && !(st->frequency_divider_op & (1u << a)))))
            return 0;
        u32 j = n++;
        while (j && st->vertex_attribs[order[j - 1]].offset > v->offset) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = a;
    }
    if (!n)
        return 0;
    for (u32 i = 0; i < n; i++) {
        u32 a = order[i];
        const rsx_vertex_attrib *v = &st->vertex_attribs[a];
        u32 off = v->offset & 0x7fffffff, loc = (v->offset >> 31) ^ 1u, c = v->size ? v->size : 4;
        if (c > 4)
            c = 4;
        /* CMP always stores a single 11:11:10 word, even for size 1. */
        u32 width = pull_width(v->type, c);
        PullGroup *g = plan->groups ? &plan->group[plan->groups - 1] : NULL;
        if (width > v->stride)
            return 0;
        if (!g || g->local != loc || g->stride != v->stride || (u64)off + width > (u64)g->off + g->stride) {
            if (g)
                plan->stride += (g->bytes + 3) & ~3u;
            g = &plan->group[plan->groups++];
            g->off = off;
            g->local = loc;
            g->stride = v->stride;
            g->dst = plan->stride;
        }
        u32 end = off - g->off + width;
        if (end > g->bytes)
            g->bytes = end;
        u32 *d = plan->meta.desc[a];
        d[0] = g->dst + off - g->off;
        d[2] = v->type | (c << 4);
        d[3] = 1;
    }
    PullGroup *final = &plan->group[plan->groups - 1];
    plan->stride += (final->bytes + 3) & ~3u;
    if (plan->stride >= 256)
        return 0;
    for (u32 a = 0; a < 16; a++)
        plan->meta.desc[a][1] = plan->stride;
    for (u32 i = 0; i < plan->groups; i++) {
        PullGroup *g = &plan->group[i];
        u64 start = (u64)g->off + (u64)lo * g->stride, end = (u64)g->off + (u64)hi * g->stride + g->bytes;
        if (end > 0x100000000ull)
            return 0;
        u32 p = cellGcmResolveLocated(g->local, (u32)start),
            z = cellGcmResolveLocated(g->local, (u32)(end - 1));
        if (p == UINT32_MAX || z == UINT32_MAX || (u64)p + end - start - 1 != z ||
            (g->local && (u64)cellGcmResolveLocated(1, g->off) + (u64)lo * g->stride != p) ||
            !pull_readable(vm_base + p, end - start))
            return 0;
        if (!g->local)
            for (u64 at = (start + 0x100000ull) & ~0xfffffull; at < end; at += 0x100000ull)
                if ((u64)cellGcmResolveLocated(0, (u32)at) != (u64)p + at - start)
                    return 0;
        g->origin = (uintptr_t)(vm_base + p) - (u64)lo * g->stride;
    }
    return 1;
}
static int pull_make_plan(const rsx_state *st, u32 first, u32 count, PullPlan *plan)
{
    return pull_plan_for_range(st, first, count, plan, 0);
}
static void pull_pack(const PullPlan *p, u32 vi, u8 *out)
{
    for (u32 i = 0; i < p->groups; i++) {
        const PullGroup *g = &p->group[i];
        memcpy(out + g->dst, (const void *)(g->origin + (u64)vi * g->stride), g->bytes);
        u32 pad = (-g->bytes) & 3;
        if (pad)
            memset(out + g->dst + g->bytes, 0, pad);
    }
}

/* Reserve a full conventional vertex for every remapped index. Should the
 * variant fail, expand backwards without rereading any guest memory. */
static void pull_expand(const PullMeta *meta, u8 *base, u32 count)
{
    while (count) {
        float v[16][4];
        --count;
        pull_decode(meta, base, count, v);
        memcpy(base + (u64)count * sizeof v, v, sizeof v);
    }
}
static PullMeta *pull_meta(u32 slot)
{
    return (PullMeta *)((u8 *)s_d3d.vp_cb_mapped +
                        ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE + 8448);
}
static void pull_restore(D3D12DrawRecord *dr)
{
    if (!dr->indexed || !dr->packed)
        return;
    u8 *ptr = (u8 *)s_d3d.vp_vb_mapped + (u64)s_d3d.vp_parity * MAX_VERTICES * 256u +
              dr->vb_byte_offset;
    pull_expand(pull_meta(dr->cb_slot), ptr, dr->vertex_count);
    dr->packed = 0;
}
static int pull_slot(D3D12DrawRecord *dr)
{
    if (dr->indexed && dr->packed) {
        if (dr->vs_idx >= 0 && dr->vs_idx < s_d3d.vp_vs_n &&
            s_d3d.vp_vs[dr->vs_idx].hash == dr->packed_hash)
            return dr->vs_idx + VP_VS_CACHE;
        pull_restore(dr);
    }
    return dr->vs_idx;
}
#endif
