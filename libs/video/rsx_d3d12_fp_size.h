#ifndef PS3RECOMP_RSX_D3D12_FP_SIZE_H
#define PS3RECOMP_RSX_D3D12_FP_SIZE_H

#include <windows.h>
#include <psapi.h>
#if PSAPI_VERSION < 2
#pragma comment(lib, "psapi.lib")
#endif
#include "rsx_fp_decompiler.h"

#define RSX_D3D12_FP_MAX_BYTES 0x10000u

/* VirtualQuery can walk the rest of a multi-GiB guest mapping even
 * when only a couple of pages are needed. Check resident pages in bounded
 * batches. Missing working-set data says nothing about access, so retain the
 * committed-region check for cold pages. Never touch a guard as a probe. */
static u32 d3d12_read_span(const u8* ptr, u32 limit)
{
    if (!limit || !ptr) return 0;
    const uintptr_t start = (uintptr_t)ptr;
    if (start + limit < start) return 0;
    uintptr_t page = start & ~(uintptr_t)4095;
    const uintptr_t last = (start + limit - 1) & ~(uintptr_t)4095;
    DWORD prot = 0;
    PSAPI_WORKING_SET_EX_INFORMATION pages[32];
    while (page <= last) {
        unsigned count = (unsigned)((last - page) / 4096) + 1;
        if (count > 32) count = 32;
        for (unsigned i = 0; i < count; ++i)
            pages[i].VirtualAddress = (void*)(page + 4096u * i);
        if (!QueryWorkingSetEx(GetCurrentProcess(), pages, (DWORD)(count * sizeof pages[0])))
            goto cold;
        for (unsigned i = 0; i < count; ++i, page += 4096) {
            if (!pages[i].VirtualAttributes.Valid) goto cold;
            DWORD current = pages[i].VirtualAttributes.Win32Protection;
            if (!current) goto cold;
            if (!prot) prot = current;
            if (current != prot || (current & (PAGE_GUARD | PAGE_NOACCESS | PAGE_EXECUTE)))
                return page > start ? (u32)(page - start) : 0;
        }
    }
    return limit;
cold:
    {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery(ptr, &m, sizeof m) || m.State != MEM_COMMIT ||
            (m.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_EXECUTE))) return 0;
        const SIZE_T n = m.RegionSize - (start - (uintptr_t)m.BaseAddress);
        return n < limit ? (u32)n : limit;
    }
}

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
    const u32 available = d3d12_read_span(ptr, limit);
    if (available <= prefix) return 0;
    const u32 rest = rsx_fp_program_size(ptr + resume, (u32)available - resume);
    return rest ? resume + rest : 0;
}

static u32 d3d12_fp_program_size(const u8* ptr)
{
    return d3d12_fp_size_bounded(ptr, RSX_D3D12_FP_MAX_BYTES);
}

#endif
