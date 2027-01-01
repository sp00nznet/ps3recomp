/* Optional guard-page tracking hooks for the MFC DMA range check.
 *
 * runtime/spu/spu_vm_pagemap.c installs the table when it is linked: vm_protect
 * and vm_commit report protection/commit changes over the host-aligned range,
 * and mfc_ea_range_committed asks whether a range crosses a guard page. A
 * target that links neither the SPU page map nor DMA keeps the null table and
 * behaves as before. */
#ifndef VM_GUARD_HOOKS_H
#define VM_GUARD_HOOKS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*note_protect)(uint32_t addr, uint64_t size, int accessible);
    int (*range_has_guard)(uint32_t first, uint32_t last);
} ps3_vm_guard_hooks;

#if defined(_MSC_VER) || defined(__MINGW32__)
__declspec(selectany) ps3_vm_guard_hooks ps3_vm_guard_hook = {0};
#else
__attribute__((weak)) ps3_vm_guard_hooks ps3_vm_guard_hook = {0};
#endif

static inline void vm_guard_note_protect(uint32_t addr, uint64_t size, int accessible)
{
    if (ps3_vm_guard_hook.note_protect)
        ps3_vm_guard_hook.note_protect(addr, size, accessible);
}

static inline int vm_guard_range_has(uint32_t first, uint32_t last)
{
    return ps3_vm_guard_hook.range_has_guard
        ? ps3_vm_guard_hook.range_has_guard(first, last) : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* VM_GUARD_HOOKS_H */
