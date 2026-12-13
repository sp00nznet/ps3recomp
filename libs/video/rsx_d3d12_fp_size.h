#ifndef PS3RECOMP_RSX_D3D12_FP_SIZE_H
#define PS3RECOMP_RSX_D3D12_FP_SIZE_H

#include <windows.h>
#include "rsx_fp_decompiler.h"

#define RSX_D3D12_FP_MAX_BYTES 0x10000u

/* The caller supplies the same readable 4 KiB prefix used by the old path.
 * Ordinary programs never query virtual memory. Extend only when END lies
 * beyond that prefix, bounded by the committed region and a 64 KiB ceiling. */
static u32 d3d12_fp_size_bounded(const u8* ptr, u32 limit)
{
    if (!ptr || limit < 16) return 0;
    if (limit > RSX_D3D12_FP_MAX_BYTES) limit = RSX_D3D12_FP_MAX_BYTES;
    u32 resume = 0;
    const u32 prefix = limit < 4096 ? limit : 4096;
    const u32 short_size = rsx_fp_program_prefix(ptr, prefix, &resume);
    if (short_size || prefix == limit) return short_size;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    SIZE_T available = mbi.RegionSize - (SIZE_T)(ptr - (const u8*)mbi.BaseAddress);
    if (available > limit) available = limit;
    if (available <= prefix) return 0;
    const u32 rest = rsx_fp_program_size(ptr + resume, (u32)available - resume);
    return rest ? resume + rest : 0;
}

static u32 d3d12_fp_program_size(const u8* ptr)
{
    return d3d12_fp_size_bounded(ptr, RSX_D3D12_FP_MAX_BYTES);
}

#endif
