/* Plan the additional subresources of packed 2D textures. The base
 * footprint and cube path remain owned by the uploader. */
#ifndef RSX_D3D12_MIP_PLAN_H
#define RSX_D3D12_MIP_PLAN_H
#include "rsx_texture_layout.h"

typedef struct {
    rsx_tex_level levels[RSX_MAX_TEXTURE_LEVELS];
    u64 offsets[RSX_MAX_TEXTURE_LEVELS];
    u32 count, bytes;
} RSXMipPlan;

static int rsx_mip_plan(RSXMipPlan* plan, u32 fmt, u32 w, u32 h, u32 mips,
                        u32 pitch, u32 address, u64* upload)
{
    u64 span = 0;
    plan->count = rsx_texture_mip_chain(fmt, w, h, mips, pitch, plan->levels);
    if (!plan->count) return 0;
    for (u32 i = 0; i < plan->count; ++i) {
        const rsx_tex_level* lv = &plan->levels[i];
        if (lv->offset != span || !lv->tl.rows || !lv->tl.row_bytes) return 0;
        span += (u64)lv->tl.row_bytes * lv->tl.rows;
        if (span > 0xffffffffu || span + address > 0x100000000ull) return 0;
        if (!i) continue;
        plan->offsets[i] = (*upload + 511ull) & ~511ull;
        *upload = plan->offsets[i] + (((u64)lv->tl.dst_row_bytes + 255) & ~255ull) * lv->tl.rows;
    }
    plan->bytes = (u32)span;
    return 1;
}
#endif
