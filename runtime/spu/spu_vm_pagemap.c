/* Committed-page bitmap: one bit per 64 KB page across the 4 GB guest space
 * (8 KB total). The MFC DMA guard (mfc_ea_range_committed in spu_dma.h) tests
 * these bits instead of calling VirtualQuery per transfer -- the syscall version
 * measured 94 CPU-s in a 50 s run.
 *
 * Storage lives here, in the runtime, because spu_dma.h is a header inlined into
 * whichever TU handles MFC (the runtime's spu_channels.c, or a per-game override
 * of it). It used to be defined in lbp/main.cpp, which made every other port fail
 * to link. Titles whose demand-commit fault handler seeds the bitmap just declare
 * `extern uint8_t g_vm_page_bitmap[65536/8]` and set bits; the guard treats it as
 * a self-healing cache (miss -> one VirtualQuery -> remember), so a port that
 * never seeds it is correct, just slower on first touch per page. */

unsigned char g_vm_page_bitmap[65536 / 8];

/* 4 KiB guard-page map for pages made PROT_NONE through vm_protect. The MFC
 * range check sees only 64 KiB page bases in g_vm_page_bitmap/VirtualQuery, so
 * a guard page inside a readable 64 KiB chunk was missed and memcpy faulted.
 * One bit per 64 KiB chunk says quickly whether to walk its 16 4 KiB bits. */
#include "../memory/vm_guard_hooks.h"

static unsigned char g_vm_guard64[65536 / 8];
static unsigned char g_vm_guard4k[(1u << 20) / 8];

static void vm_guard_note_protect_impl(uint32_t addr, uint64_t size, int accessible)
{
    if (!size) return;
    uint64_t last = (uint64_t)addr + size - 1u;
    if (last > 0xFFFFFFFFull) last = 0xFFFFFFFFull;
    uint32_t p0 = addr >> 12;
    uint32_t p1 = (uint32_t)(last >> 12);
    for (uint32_t p = p0; p <= p1; p++) {
        unsigned char bit = (unsigned char)(1u << (p & 7u));
        if (accessible) {
            g_vm_guard4k[p >> 3] &= (unsigned char)~bit;
        } else {
            g_vm_guard4k[p >> 3] |= bit;
            uint32_t g = p >> 4;
            g_vm_guard64[g >> 3] |= (unsigned char)(1u << (g & 7u));
        }
    }
}

static int vm_guard_range_has_impl(uint32_t first, uint32_t last)
{
    uint32_t g = first >> 16, glast = last >> 16;
    for (;;) {
        if ((g_vm_guard64[g >> 3] >> (g & 7u)) & 1u) {
            uint32_t lo = g << 16;
            if (lo < first) lo = first;
            uint32_t hi = ((g + 1u) << 16) - 1u;
            if (hi > last) hi = last;
            uint32_t p0 = lo >> 12, p1 = hi >> 12;
            for (uint32_t p = p0; p <= p1; p++)
                if (g_vm_guard4k[p >> 3] & (1u << (p & 7u))) return 1;
        }
        if (g == glast) break;
        g++;
    }
    return 0;
}

static void vm_guard_install(void)
{
    ps3_vm_guard_hook.note_protect = vm_guard_note_protect_impl;
    ps3_vm_guard_hook.range_has_guard = vm_guard_range_has_impl;
}

#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
static void __cdecl vm_guard_ctor(void) { vm_guard_install(); }
__declspec(allocate(".CRT$XCU")) void (__cdecl* vm_guard_ctor_)(void) = vm_guard_ctor;
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void vm_guard_ctor(void) { vm_guard_install(); }
#endif
