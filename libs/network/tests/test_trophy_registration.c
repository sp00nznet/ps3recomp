/* clang -std=gnu17 -I include libs/network/tests/test_trophy_registration.c
 * libs/system/cellSysutil.c -Wl,-dead_strip -pthread -o /tmp/test_trophy_registration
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
/* g_ps3_guest_caller is cellSysutil.c's (defining it here too is a duplicate
 * symbol under gcc). cellSysutilCheckCallback also pumps the message dialog,
 * the PSN room transport and the PSN terms check; none is under test here. */
void cellMsgDialog_tick(void) {}
void np_psnr_pump(void) {}
void ps3_np_eula_tick(void) {}
static unsigned calls;
static void callback(u32 opd, u64 context, u64 status, u64 completed, u64 total,
                     u64 arg, u64 a, u64 b, u64 c)
{
    assert(opd == 0x300 && context == 1 && arg == 0xCAFE);
    assert(!completed && !total && !a && !b && !c);
    assert(status == (calls ? 8 : 3)); calls++;
}
static int hooked = -1;
static void on_unlock(int id) { assert(ps3_trophy_unlock_time(id)); hooked = id; }
int main(void)
{
    char root[] = "/tmp/ps3recomp-trophy-XXXXXX";
    assert(mkdtemp(root));
    vm_base = calloc(1, 65536); assert(vm_base);
    strcpy((char*)vm_base + 0x400, root);
    sceNpTrophySetStoragePath((void*)0x400);
    memcpy(vm_base + 0x100, "NPWR00000", 10);
    assert(sceNpTrophyInit(NULL, 0, 0, 0) == CELL_OK);
    assert(sceNpTrophyCreateContext((void*)0x200, (void*)0x100, NULL, 0) == CELL_OK);
    assert(sceNpTrophyCreateHandle((void*)0x204) == CELL_OK);
    assert(sceNpTrophyGetRequiredDiskSpace(1, 1, (void*)0x208, 0) == CELL_OK);
    assert(vm_read64(0x208) == TROPHY_PACK_SIZE);
    assert(sceNpTrophyRegisterContext(1, 1, 0x300, 0xCAFE, 0) == SCE_NP_TROPHY_ERROR_UNKNOWN);
    g_ps3_guest_caller = callback;
    assert(sceNpTrophyRegisterContext(1, 1, 0x300, 0xCAFE, 0) == CELL_OK);
    assert(calls == 1 && s_contexts[1].registered);
    /* Registration installed the set: nothing more to install. */
    assert(sceNpTrophyGetRequiredDiskSpace(1, 1, (void*)0x208, 0) == CELL_OK);
    assert(vm_read64(0x208) == 0);
    cellSysutilCheckCallback(); assert(calls == 2);
    cellSysutilCheckCallback(); assert(calls == 2);
    /* The host hears of an unlock once, and can ask when it was. */
    s_contexts[1].total_trophies = 3;
    ps3_trophy_set_unlock_hook(on_unlock);
    assert(!ps3_trophy_unlock_time(2) && !ps3_trophy_unlock_time(-1));
    assert(sceNpTrophyUnlockTrophy(1, 1, 2, NULL) == CELL_OK);
    assert(hooked == 2 && ps3_trophy_unlock_time(2) > 1 && !ps3_trophy_unlock_time(1));
    hooked = -1;
    assert(sceNpTrophyUnlockTrophy(1, 1, 2, NULL) == SCE_NP_TROPHY_ERROR_ALREADY_UNLOCKED);
    assert(SCE_NP_TROPHY_ERROR_ALREADY_UNLOCKED == (s32)0x80022915);   /* np/trophy.h */
    assert(hooked == -1);
    ps3_trophy_set_unlock_hook(NULL);
    assert(sceNpTrophyUnlockTrophy(1, 1, 0, NULL) == CELL_OK);
    assert(sceNpTrophyTerm() == CELL_OK);
    char file[256]; snprintf(file, sizeof(file), "%s/NPWR00000.json", root);
    assert(unlink(file) == 0); assert(rmdir(root) == 0); free(vm_base);
    puts("Trophy registration delivers installed and deferred completion statuses");
}
