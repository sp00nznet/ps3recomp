/* clang -std=gnu17 -I include libs/network/tests/test_trophy_start.c
 *   -Wl,-dead_strip -o /tmp/test_trophy_start && /tmp/test_trophy_start
 */
#include "../sceNpTrophy.c"
#include <assert.h>
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
int main(void)
{
    vm_base = calloc(1, 65536);
    assert(vm_base);
    memcpy(vm_base + 0x100, "NPWR00000", 9);
    assert(sceNpTrophyCreateContext((void*)0x200, (void*)0x100, NULL, 0) ==
           SCE_NP_TROPHY_ERROR_NOT_INITIALIZED);
    assert(sceNpTrophyInit(NULL, 0, 0, 0) == CELL_OK);
    assert(sceNpTrophyCreateContext(NULL, (void*)0x100, NULL, 0) ==
           SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT);
    for (int i = 0; i < SCE_NP_TROPHY_MAX_CONTEXTS; i++) {
        assert(sceNpTrophyCreateContext((void*)0x200, (void*)0x100, NULL, 0) == CELL_OK);
        assert(vm_read32(0x200) == (u32)(i + 1));
        assert(sceNpTrophyCreateHandle((void*)0x204) == CELL_OK);
        assert(vm_read32(0x204) == (u32)(i + 1));
    }
    assert(sceNpTrophyCreateContext((void*)0x200, (void*)0x100, NULL, 0) == SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY);
    assert(sceNpTrophyCreateHandle((void*)0x204) == SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY);
    assert(sceNpTrophyDestroyContext(0) == SCE_NP_TROPHY_ERROR_INVALID_CONTEXT);
    assert(sceNpTrophyDestroyHandle(0) == SCE_NP_TROPHY_ERROR_INVALID_HANDLE);
    assert(sceNpTrophyInit(NULL, 0, 0, 0) == SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED);
    assert(sceNpTrophyGetRequiredDiskSpace(1, 1, (void*)0x208, 0) == CELL_OK);
    assert(vm_read64(0x208) == 1024 * 1024);

    /* GetGameInfo and GetTrophyInfo must write integer fields big-endian. */
    s_contexts[1].registered = 1;
    s_contexts[1].unlocked[3] = 1;
    s_contexts[1].unlock_time[3] = 0x0102030405060708ULL;
    assert(sceNpTrophyGetGameInfo(1, 1, (void*)0x1000, (void*)0x2000) == CELL_OK);
    assert(vm_read32(0x1000 + offsetof(SceNpTrophyGameDetails, numTrophies)) == 32);
    assert(vm_read32(0x1000 + offsetof(SceNpTrophyGameDetails, numPlatinum)) == 1);
    assert(vm_read32(0x1000 + offsetof(SceNpTrophyGameDetails, numGold))     == 2);
    assert(vm_read32(0x1000 + offsetof(SceNpTrophyGameDetails, numSilver))   == 8);
    assert(vm_read32(0x1000 + offsetof(SceNpTrophyGameDetails, numBronze))   == 21);
    assert(vm_read32(0x2000 + offsetof(SceNpTrophyGameData, unlockedTrophies)) == 1);
    assert(vm_read32(0x2000 + offsetof(SceNpTrophyGameData, unlockedPlatinum)) == 0);
    assert(vm_read32(0x2000 + offsetof(SceNpTrophyGameData, unlockedGold))     == 0);
    assert(vm_read32(0x2000 + offsetof(SceNpTrophyGameData, unlockedSilver))   == 0);
    assert(vm_read32(0x2000 + offsetof(SceNpTrophyGameData, unlockedBronze))   == 1);

    assert(sceNpTrophyGetTrophyInfo(1, 1, 3, (void*)0x3000, (void*)0x4000) == CELL_OK);
    assert(vm_read32(0x3000 + offsetof(SceNpTrophyDetails, trophyId))    == 3);
    assert(vm_read32(0x3000 + offsetof(SceNpTrophyDetails, trophyGrade)) == SCE_NP_TROPHY_GRADE_BRONZE);
    assert(vm_read8(0x3000  + offsetof(SceNpTrophyDetails, hidden))      == 0);
    assert(vm_read64(0x4000 + offsetof(SceNpTrophyData, timestamp))      == 0x0102030405060708ULL);
    assert(vm_read32(0x4000 + offsetof(SceNpTrophyData, trophyId))       == 3);
    assert(vm_read8(0x4000  + offsetof(SceNpTrophyData, unlocked))       == 1);
    s_contexts[1].registered = 0;

    assert(sceNpTrophyDestroyContext(SCE_NP_TROPHY_MAX_CONTEXTS) == CELL_OK);
    assert(sceNpTrophyDestroyHandle(SCE_NP_TROPHY_MAX_HANDLES) == CELL_OK);
    assert(s_contexts[1].in_use && s_handles[1].in_use);
    assert(sceNpTrophyTerm() == CELL_OK);
    free(vm_base);
    puts("Trophy initialization and guest-endian checks passed");
}
