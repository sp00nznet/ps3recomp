#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#ifdef PS3RECOMP_PPU_STORE_OBSERVER
/* Covers VM_WRITE_COH stores only. The callback may run concurrently.
 * Register before starting guest threads and keep callback state alive
 * through thread shutdown. Do not issue recursive guest writes here. */
typedef void (*ppu_store_observer)(uint32_t address, uint32_t bytes);
void ppu_set_store_observer(ppu_store_observer callback);

/* Optional per-thread prefilter for one callback. The caller retains a
 * 65536-byte array, indexed by the low 16 bits of the 4 KiB page number.
 * A zero excludes every alias of that page. Keep it live and update it
 * on this thread before guest stores. NULL pages means no filtering. */
void ppu_store_filter_pages(ppu_store_observer callback, const uint8_t* pages);

static inline int ppu_store_intersects(const uint8_t* pages, uint32_t addr, uint32_t size)
{
    if (!pages || !size || size > 4096) return 1;
    if (pages[(addr >> 12) & 65535u]) return 1;
    if ((addr & 4095u) <= 4096u - size) return 0;
    return pages[((addr + size - 1u) >> 12) & 65535u] != 0;
}
#endif
#ifdef __cplusplus
}
#endif
