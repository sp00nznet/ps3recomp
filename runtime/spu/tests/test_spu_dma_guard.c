/* MFC DMA range check against a 4 KiB guard page inside a committed 64 KiB
 * guest chunk (runtime/spu/spu_dma.h, runtime/memory/vm.h,
 * runtime/spu/spu_vm_pagemap.c). On POSIX the DMA is refused; on Windows it
 * goes ahead, as a PPU store does, and the port's fault handler opens the page. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../memory/vm.h"
#include "../spu_dma.h"

uint8_t* vm_base;
uint32_t ppu_vm_size;

static int g_fail;
#define CHECK(cond, what) do {                                        \
    if (!(cond)) { printf("[FAIL] %s\n", what); g_fail++; }           \
    else printf("[PASS] %s\n", what);                                 \
} while (0)

#ifdef _WIN32
/* vm_commit_veh of templates/project/main.cpp, over this fixture's arena. */
static LONG WINAPI commit_on_fault(EXCEPTION_POINTERS* ep)
{
    const uintptr_t at = ep->ExceptionRecord->ExceptionInformation[1], base = (uintptr_t)vm_base;
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        at >= base && at < base + ppu_vm_size &&
        VirtualAlloc((void*)(at & ~(uintptr_t)0xFFFF), 0x10000, MEM_COMMIT, PAGE_READWRITE))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

int main(void)
{
#ifdef _WIN32
    void* mem = VirtualAlloc(NULL, 0x20000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) return 2;
    AddVectoredExceptionHandler(1, commit_on_fault);
#else
    void* mem = NULL;
    if (posix_memalign(&mem, 65536, 0x20000) != 0 || !mem) return 2;
#endif
    memset(mem, 0, 0x20000);
    vm_base = (uint8_t*)mem;
    ppu_vm_size = 0x20000;

    /* 64 KiB aligned guest chunk at 0x10000; the guard is the next host page,
     * still inside the chunk (4 KiB Linux, 16 KiB Apple silicon). Warm the
     * 64 KiB committed bitmap through the safe first page. */
    const uint32_t base = 0x10000u;
    const uint32_t hp = vm_host_page_size();
    const uint32_t guard = base + hp;
    CHECK(mfc_ea_range_committed(base, 0x100u), "a readable page is accepted");
    CHECK(vm_protect(guard, 0x1000u, 0, 0, 0) == CELL_OK, "vm_protect guards a host page");
#ifdef _WIN32
    CHECK(mfc_ea_range_committed(base, hp + 0x100u), "a DMA spanning the guard page goes ahead");
    memset(vm_base + base, 0x5A, hp + 0x100u);
    CHECK(vm_base[guard + 0xFF] == 0x5A, "and the fault handler opens the page for it");
#else
    CHECK(!mfc_ea_range_committed(base, hp + 0x100u),
          "a DMA range spanning the guard page is rejected");
    CHECK(!mfc_ea_range_committed(guard, 0x100u),
          "a DMA range starting in the guard page is rejected");
    CHECK(mfc_ea_range_committed(base, 0x100u),
          "a DMA range ending before the guard page is accepted");
    CHECK(vm_protect(guard, 0x1000u, 1, 1, 0) == CELL_OK,
          "vm_protect makes the guarded page accessible again");
    CHECK(mfc_ea_range_committed(base, hp + 0x100u),
          "the range is accepted again once vm_protect clears the guard");
    CHECK(vm_protect(guard, 0x1000u, 0, 0, 0) == CELL_OK,
          "vm_protect guards the page again");
    CHECK(!mfc_ea_range_committed(guard, 0x100u),
          "the guard is rejected again after vm_protect");
    CHECK(vm_commit(guard, 0x1000u) == CELL_OK,
          "vm_commit makes the guarded range writable");
    CHECK(mfc_ea_range_committed(base, hp + 0x100u) &&
          mfc_ea_range_committed(guard, 0x100u),
          "the range is accepted after vm_commit clears the guard");

    free(mem);
#endif
    printf("DMA guard-page test: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
