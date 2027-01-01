/* cellSpurs argument limits. Manufactured policy module only, no game code. */
#include "../libs/spurs/cellSpurs.c"
#include <assert.h>
#include <stdatomic.h>
#include "../runtime/spu/spu_coherency.h"

void spu_indirect_branch(spu_context*);
uint8_t* vm_base;
uint32_t ppu_vm_size=0x20000;
int g_resv_store_active;
uint32_t g_ww_lo,g_ww_hi,g_barrier_sync_watch;
uint32_t g_spu_image_src_ea,g_spu_image_ls_start,g_spu_image_span;
unsigned long long ps3_ms_now(void) { LARGE_INTEGER n,f; QueryPerformanceCounter(&n); QueryPerformanceFrequency(&f); return n.QuadPart*1000/f.QuadPart; }
void ppu_resv_break_store(uint64_t ea) {(void)ea;}
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w){(void)a;(void)v;(void)w;}
void sys_event_queue_cancel_by_id(u32 id) {(void)id;}
void sys_event_queue_uncancel_by_id(u32 id) {(void)id;}
void (*g_rsx_main_release_hook)(uint32_t line);   /* libs/video/rsx_commands.c */
void ydkj_wake_all_event_flags(void) {}
uint64_t spurs_pm_build_context(uint8_t* ls,uint32_t a,uint32_t b,uint32_t c,uint32_t d){(void)ls;(void)a;(void)b;(void)c;(void)d;return 0;}
void spu_thread_publish_ctx(uint32_t tid,void* ctx){(void)tid;(void)ctx;}

static atomic_uint gate;
static void hold_policy(spu_context* c)
{
    u32 ea=spu_ls_read32(c,0x1C4),wid=spu_ls_read32(c,0x1DC);
    while(!atomic_load(&gate)) Sleep(1);
    vm_write8(ea+0x80+wid,3);
    c->pc=SPURS_PM_EXIT_TO_KERNEL_LS;spu_indirect_branch(c);
}
static void finalize(u32 ea)
{
    for(unsigned i=0;i<3000;i++) {
        s32 rc=cellSpursFinalize((CellSpurs*)(uintptr_t)ea);
        if (!rc) return;
        assert((u32)rc==CELL_SPURS_CORE_ERROR_BUSY);Sleep(1);
    }
    assert(!"finalize failed");
}

static void check_lane_count(u32 requested, u32 expected)
{
    const u32 ea = 0x1000, info = 0xA000;
    CellSpursAttribute* attr = (CellSpursAttribute*)0xB000;
    assert((u32)cellSpursInitialize((CellSpurs*)(uintptr_t)ea, 0, 0, 0, 0) ==
           CELL_SPURS_CORE_ERROR_INVAL);
    assert((u32)cellSpursInitialize((CellSpurs*)(uintptr_t)ea, 7, 0, 0, 0) ==
           CELL_SPURS_CORE_ERROR_INVAL);
    for (unsigned api = 0; api < 3; ++api) {
        if (api == 0) {
            assert(cellSpursInitialize((CellSpurs*)(uintptr_t)ea,
                                      (s32)requested, 0, 0, 0) == 0);
        } else {
            assert(cellSpursAttributeInitialize(attr, (s32)requested, 0, 0, 0) == 0);
            assert((api == 1
                ? cellSpursInitializeWithAttribute((CellSpurs*)(uintptr_t)ea, attr)
                : cellSpursInitializeWithAttribute2((CellSpurs*)(uintptr_t)ea, attr)) == 0);
        }
        assert(vm_read8(ea + SPURS_NSPUS) == expected);
        memset(vm_base + info, 0xEE, 0x60);
        assert(cellSpursGetInfo(ea, info) == 0);
        assert(vm_read32(info) == expected);
        for (u32 lane = 0; lane < CELL_SPURS_MAX_SPU; ++lane)
            assert((vm_read32(info + 0x28 + lane * 4) != 0) == (lane < expected));
        assert(vm_read32(info + 0x48) == 0xEEEEEEEEu);
        finalize(ea);
    }
    puts("SPURS lane count reaches guest state and GetInfo PASS");
}

int main(int argc, char** argv)
{
    vm_base=calloc(1,ppu_vm_size);assert(vm_base);
    if (argc == 3) {
        check_lane_count((u32)strtoul(argv[1], NULL, 10),
                         (u32)strtoul(argv[2], NULL, 10));
        free(vm_base);
        return 0;
    }
    memset(vm_base+0x9000,0x11,16);
    spu_workload_register_img(spu_workload_fingerprint(vm_base+0x9000,16),hold_policy,77,"api limits fixture");
    assert(cellSpursInitialize((CellSpurs*)0x1000,2,0,0,0)==0);

    /* maxContention is a u8 in the instance; 256 must not wrap to 0 ("none"). */
    assert(cellSpursAddWorkload((CellSpurs*)0x1000,(u32*)0x8000,(void*)0x9000,16,0,NULL,1,256)==0);
    assert(vm_read32(0x8000)==0);
    assert(vm_read8(0x1000+SPURS_WKL_MAXCONT)==CELL_SPURS_MAX_SPU);
    assert(cellSpursSetMaxContention((CellSpurs*)0x1000,0,300)==0);
    assert(vm_read8(0x1000+SPURS_WKL_MAXCONT)==CELL_SPURS_MAX_SPU);
    assert(cellSpursSetMaxContention((CellSpurs*)0x1000,0,3)==0);
    assert(vm_read8(0x1000+SPURS_WKL_MAXCONT)==3);
    puts("SPURS maxContention above 8 clamps instead of wrapping PASS");

    /* RequestIdleSpu on a slot that is not in use must fail and leave it alone. */
    assert((u32)cellSpursRequestIdleSpu(0x1000,5,2)==CELL_SPURS_CORE_ERROR_SRCH);
    assert(vm_read8(0x1000+SPURS_WKL_IDLE2+5)==0);
    assert((u32)cellSpursRequestIdleSpu(0x1000,16,2)==CELL_SPURS_CORE_ERROR_INVAL);
    assert(cellSpursRequestIdleSpu(0x1000,0,2)==0);
    assert(vm_read8(0x1000+SPURS_WKL_IDLE2)==2);
    puts("SPURS RequestIdleSpu rejects a workload slot that is not in use PASS");

    /* cellSpursGetInfo hands out the SPU thread ids a title passes to sys_spu_thread_write_snr; cellSpurs_post_snr,
     * which the syscall falls back to for an id with no thread of its own, takes those and nothing else. */
    memset(vm_base+0xA000,0xEE,0x60);
    assert(cellSpursGetInfo(0x1000,0xA000)==0);
    assert(vm_read32(0xA000)==2);                                  /* nSpus */
    u32 group=vm_read32(0xA024),t0=vm_read32(0xA028),t1=vm_read32(0xA02C);
    assert(group && t0 && t1 && t0!=t1 && group!=t0);
    assert(vm_read32(0xA030)==0 && vm_read32(0xA044)==0);          /* the slots of SPUs this instance lacks */
    assert(vm_read32(0xA048)==0xEEEEEEEEu);                        /* and nothing written past the struct */
    assert(cellSpurs_post_snr(t0,0,0x11)==0 && cellSpurs_post_snr(t1,1,0x22)==0);
    assert(cellSpurs_post_snr(t0,2,1)==-1);                        /* SNR 2 does not exist */
    assert(cellSpurs_post_snr((t0&~0xFu)|2,0,1)==-1);              /* nor does SPU 2 of a 2-SPU instance */
    assert(cellSpurs_post_snr(group,0,1)==-1);                     /* the group id is no SPU thread */
    assert(cellSpurs_post_snr(0x1000,0,1)==-1);                    /* an id of another kind */
    puts("SPURS GetInfo SPU thread ids take sys_spu_thread_write_snr PASS");

    atomic_store(&gate,1);
    finalize(0x1000);

    /* With 32 workloads those bytes are ready counts 16-31, so the call must
     * refuse and leave them alone. */
    assert(cellSpursAttributeInitialize((CellSpursAttribute*)0xB000,2,0,0,0)==0);
    assert(cellSpursInitializeWithAttribute2((CellSpurs*)0x1000,(CellSpursAttribute*)0xB000)==0);
    for(u32 w=0;w<17;w+=16) assert((u32)cellSpursRequestIdleSpu(0x1000,w,7)==0x8041080Fu);
    for(u32 w=0;w<16;w++) assert(vm_read8(0x1000+SPURS_WKL_IDLE2+w)==0);
    puts("SPURS RequestIdleSpu leaves a 32-workload instance's ready counts alone PASS");
    finalize(0x1000);
    free(vm_base);return 0;
}
