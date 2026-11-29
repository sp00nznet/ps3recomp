/* Real Task2 HLE, BE layout builder, async ELF dispatch, context builder and
 * coherence. Only unrelated policy/job entry points and LV2 allocation are
 * stubbed. Controlled unlock/dispatch boundaries make interleavings repeatable. */
#include "../runtime/platform/win32_compat.h"
#include "../runtime/spu/spu_coherency.h"
#include "../runtime/spu/spu_workload.h"
#include <assert.h>
#include <stdatomic.h>
static void fixture_unlock(void);
static int fixture_dispatch(const uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t);
static void fixture_sleep(unsigned);
#define spu_lockline_unlock fixture_unlock
#define spu_workload_dispatch_task fixture_dispatch
#define Sleep fixture_sleep
#include "../libs/spurs/cellSpurs.c"
#undef Sleep
#undef spu_workload_dispatch_task
#undef spu_lockline_unlock

uint8_t* vm_base;
uint32_t ppu_vm_size = 0x30000;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi, g_barrier_sync_watch;
void (*g_rsx_main_release_hook)(uint32_t);
void (*g_spu_out_mbox_hook)(uint32_t, uint32_t, int, uint32_t);
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
unsigned long long ps3_ms_now(void) { return 0; }
void spu_mfc_release(spu_context* c) { (void)c; }
void spu_mfc_forget_range(uintptr_t a, uintptr_t b) { (void)a; (void)b; }
void spu_thread_publish_ctx(uint32_t t, void* c) { (void)t; (void)c; }
int spu_run_spurs_job(spu_lifted_entry_fn f, int i, uint32_t a, uint32_t s)
{ (void)f; (void)i; (void)a; (void)s; return -1; }
int spu_run_with_halt(void (*f)(spu_context*), spu_context* c) { f(c); return 0; }
int spurs_run_taskset_policy_probe(uint32_t a,uint32_t b,uint32_t c,uint64_t d,
                                   uint32_t e,uint8_t* ls,uint32_t f)
{ (void)a;(void)b;(void)c;(void)d;(void)e;(void)ls;(void)f; return -1; }
void tsp_spu_func_00000A00(spu_context* c) { (void)c; }
void ydkj_wake_all_event_flags(void) { }
/* Windows exports retain unrelated cellSpurs entry points at link time. */
void spurs_policy_release_instance(uint32_t ea) { (void)ea; abort(); }
int spurs_policy_release_workload(uint32_t ea, uint32_t id) { (void)ea; (void)id; abort(); }
void sys_event_queue_cancel_by_id(uint32_t id) { (void)id; abort(); }
void sys_event_queue_uncancel_by_id(uint32_t id) { (void)id; abort(); }
void ps3_hle_register_ctx(uint32_t id, const char* name, void (*f)(ppu_context*))
{ (void)id; (void)name; (void)f; abort(); }
void (*g_spu_line_commit_hook)(uint32_t);
int spurs_policy_post_snr(uint32_t a,uint32_t b,uint32_t c,uint32_t d)
{ (void)a;(void)b;(void)c;(void)d; abort(); }
SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls;
int spu_run_policy_module(spu_lifted_entry_fn f,int id,const uint8_t* p,uint32_t size,
                          uint64_t data,uint32_t wid,uint32_t owner,uint32_t sn)
{ (void)f;(void)id;(void)p;(void)size;(void)data;(void)wid;(void)owner;(void)sn; abort(); }
void spurs_job_set_spu_num(uint32_t n) { (void)n; abort(); }
uint32_t g_spurs_job_ls_handle;
SPURS_JOB_TLS uint32_t g_spurs_job_mbox, g_spurs_job_mbox_intr, g_spurs_job_cmd;
SPURS_JOB_TLS int g_spurs_job_mbox_valid;
int sys_event_queue_push_by_id(uint32_t id,uint64_t s,uint64_t a,uint64_t b,uint64_t c)
{ (void)id;(void)s;(void)a;(void)b;(void)c; abort(); }
void spu_ch_wake(spu_context* c) { (void)c; } /* no SPU instruction waits here */
int64_t sys_event_flag_create_host(uint32_t out, uint64_t pattern)
{ static uint32_t next = 1; (void)pattern; vm_write32(out, next++); return 0; }

#ifdef _MSC_VER
#define TLS __declspec(thread)
#else
#define TLS _Thread_local
#endif
static TLS int join_hook, in_join;
static HANDLE checked, allow_dispatch, dispatch_ready, leaf_ready, allow_exit;
static atomic_uint dispatch_count, leaf_count;
static void wait_event(HANDLE h) { assert(WaitForSingleObject(h, 5000) == WAIT_OBJECT_0); }
static void fixture_sleep(unsigned ms) { assert(!in_join && "Join must never poll Sleep"); Sleep(ms); }
extern void spu_taskset2_set_exit(uint32_t, uint32_t, int, uint32_t);
static void fixture_unlock(void)
{
    spu_lockline_unlock();
    int hook = join_hook;
    join_hook = 0;
    if (hook == 1) {
        /* Publication completed after the predicate check, before host wait. */
        spu_taskset2_set_exit(0x1000, 7, 1, 0x89ABCDEF);
    } else if (hook == 2) {
        SetEvent(checked);
    } else if (hook == 3) {
        /* Join already captured code+state; output must keep that snapshot. */
        spu_taskset2_set_exit(0x1000, 7, 1, 0xDEADBEEF);
    }
}
static int fixture_dispatch(const uint8_t* image, uint32_t size, uint32_t args,
                            uint32_t taskset, uint32_t id)
{
    assert(taskset == 0x1000 || taskset == 0x4000);
    assert(id == 0);
    /* Both PPU creators finish preparing before either starts a worker. */
    if (atomic_fetch_add(&dispatch_count, 1) == 1) SetEvent(dispatch_ready);
    wait_event(allow_dispatch);
    assert(g_ydkj_real_taskset_ea == 0 && g_ydkj_real_taskid == 77);
    return spu_workload_dispatch_task(image, size, args, taskset, id);
}
static void leaf(spu_context* ctx)
{
    uint32_t ts = spu_ls_read32(ctx, 0x27BC);
    assert(ts == 0x1000 || ts == 0x4000);
    unsigned i = ts == 0x1000 ? 0 : 1;
    assert(spu_ls_read32(ctx, 0x27D4) == 0);
    for (unsigned k = 0; k < 4; ++k)
        assert(ctx->gpr[3]._u32[k] == 0x11220000u + i * 0x100 + k);
    assert(spu_ls_read32(ctx, 0x1C4) == (i ? 0xC000u : 0xB000u));
    assert(vm_read32(ts + CSTS_TASKINFO + TI_LS_PATTERN) == 0xF1230000u + i);
    /* Existing PM gives each host task a full LS; guest TaskInfo still keeps
     * the original BinInfo pattern. These are deliberately different fields. */
    assert(spu_ls_read32(ctx, 0x27A0) == UINT32_MAX);
    if (atomic_fetch_add(&leaf_count, 1) == 1) SetEvent(leaf_ready);
    wait_event(allow_exit);
}
static DWORD WINAPI create_thread(void* opaque)
{
    unsigned i = (unsigned)(uintptr_t)opaque;
    assert(cellSpursCreateTask2WithBinInfo(i ? 0x4000 : 0x1000,
        0x9000 + i * 4, 0x9100 + i * 0x20, 0x9200 + i * 0x10, 0) == CELL_OK);
    return 0;
}
static DWORD WINAPI join_thread(void* opaque)
{
    (void)opaque;
    in_join = 1; join_hook = 2;
    assert(cellSpursJoinTask2(0x1000, 7, 0x9300) == CELL_OK);
    in_join = 0;
    return 0;
}
static void put16(uint8_t* p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static void make_elf(void)
{
    uint32_t e = 0x10000;
    memcpy(vm_base + e, "\177ELF", 4);
    vm_base[e + 4] = 1; vm_base[e + 5] = 2; vm_base[e + 6] = 1;
    put16(vm_base + e + 0x10, 2); put16(vm_base + e + 0x12, 23);
    vm_write32(e + 0x14, 1); vm_write32(e + 0x18, 0x3000);
    vm_write32(e + 0x1c, 52); put16(vm_base + e + 0x28, 52);
    put16(vm_base + e + 0x2a, 32); put16(vm_base + e + 0x2c, 1);
    vm_write32(e + 52, 1); vm_write32(e + 56, 84); vm_write32(e + 60, 0x3000);
    vm_write32(e + 68, 16); vm_write32(e + 72, 16);
    vm_write32(e + 76, 5); vm_write32(e + 80, 16);
    assert(spu_elf_image_size(vm_base + e, 100) == 100);
    spu_workload_register_img(spu_workload_fingerprint(vm_base + e, 100), leaf, 99, "Task2 fixture");
}
static void join_tests(void)
{
    assert((u32)cellSpursJoinTask2(0, 0, 0) == CELL_SPURS_TASK_ERROR_NULL_POINTER);
    assert((u32)cellSpursJoinTask2(0x1000, 128, 0) == CELL_SPURS_TASK_ERROR_INVAL);
    assert((u32)cellSpursJoinTask2(0x100001000ull, 0, 0) == 0x8041090Du);
    assert((u32)cellSpursJoinTask2(0x1000, 0, ppu_vm_size - 3) == 0x8041090Du);
    /* Deterministic no-lost-wake test: no helper thread or timing assumption. */
    spu_taskset2_set_exit(0x1000, 7, 0, 0);
    in_join = 1; join_hook = 1;
    assert(cellSpursJoinTask2(0x1000, 7, 0x9300) == CELL_OK);
    in_join = 0;
    assert(vm_read32(0x9300) == 0x89ABCDEF);
    assert(vm_read8(0x1000 + 0x1980 + 7 * 16 + 15) == 4);
    assert(cellSpursJoinTask2(0x1000, 7, 0) == CELL_OK); /* retained cached-rejoin policy */
    puts("PASS: Task2 exit between predicate and wait is latched; cached rejoin retained");

    /* Exit-before-Join and reservation notification on JOINED publication. */
    spu_taskset2_set_exit(0x1000, 7, 1, 0x76543210);
    spu_context* reserved = calloc(1, sizeof(*reserved)); assert(reserved);
    reserved->resv_ea = 0x1000 + 0x1980 + 7 * 16; reserved->resv_valid = 1;
    spu_lockline_lock(); spu_coh_reserve(reserved, reserved->resv_ea); spu_lockline_unlock();
    in_join = 1; join_hook = 3;
    assert(cellSpursJoinTask2(0x1000, 7, 0x9300) == CELL_OK);
    in_join = 0;
    assert(vm_read32(0x9300) == 0x76543210); /* coherent snapshot, not later writer */
    assert(!reserved->resv_valid && (reserved->event_status & SPU_EVENT_LR));
    spu_coh_unregister(reserved); free(reserved);
    puts("PASS: Task2 code/state snapshot and JOINED reservation notification");

    /* Block a real second host thread, then notify through the same coherent
     * guest-store path used by PPU/SPU writers (not just set_exit). */
    spu_taskset2_set_exit(0x1000, 7, 0, 0);
    HANDLE thread = CreateThread(NULL, 0, join_thread, NULL, 0, NULL); assert(thread);
    wait_event(checked);
    assert(WaitForSingleObject(thread, 0) == WAIT_TIMEOUT);
    uint32_t rec = 0x1000 + 0x1980 + 7 * 16;
    spu_lockline_lock();
    vm_base[rec + 8] = 0x12; vm_base[rec + 9] = 0x34;
    vm_base[rec + 10] = 0x56; vm_base[rec + 11] = 0x78; vm_base[rec + 15] = 2;
    spu_coh_notify_write(rec); spu_lockline_unlock();
    wait_event(thread); CloseHandle(thread);
    assert(vm_read32(0x9300) == 0x12345678);
    vm_write8(rec + 14, 1); vm_write32(0x9300, 0xAABBCCDD);
    assert((u32)cellSpursJoinTask2(0x1000, 7, 0x9300) == CELL_SPURS_TASK_ERROR_SRCH);
    assert(vm_read32(0x9300) == 0xAABBCCDD);
    puts("PASS: Task2 blocking coherent-store wake and invalid-record output preservation");
}
int main(int argc, char** argv)
{
    (void)argv;
    vm_base = calloc(1, ppu_vm_size); assert(vm_base);
    checked = CreateEvent(NULL, TRUE, FALSE, NULL);
    allow_dispatch = CreateEvent(NULL, TRUE, FALSE, NULL);
    dispatch_ready = CreateEvent(NULL, TRUE, FALSE, NULL);
    leaf_ready = CreateEvent(NULL, TRUE, FALSE, NULL);
    allow_exit = CreateEvent(NULL, TRUE, FALSE, NULL);
    assert(checked && allow_dispatch && dispatch_ready && leaf_ready && allow_exit);
    /* Scheduler initialization is outside this fixture; real taskset creation
     * sees two registered owners, without starting unrelated policy workers. */
    s_inst[0].ea = 0xB000; s_inst[1].ea = 0xC000;
    assert(cellSpursCreateTaskset2((CellSpurs*)0xB000, (CellSpursTaskset*)0x1000, 0) == 0);
    assert(cellSpursCreateTaskset2((CellSpurs*)0xC000, (CellSpursTaskset*)0x4000, 0) == 0);
    g_ydkj_real_taskset_ea = 0; g_ydkj_real_taskid = 77; g_ydkj_real_spurs_ea = 0xDEAD;
    join_tests();
    if (argc > 1) return 0; /* bounded negative-control mode */
    make_elf();
    for (unsigned i = 0; i < 2; ++i) {
        vm_write64(0x9100 + i * 0x20, 0x10000);
        vm_write32(0x9110 + i * 0x20, 0xF1230000 + i);
        for (unsigned k = 0; k < 4; ++k)
            vm_write32(0x9200 + i * 0x10 + k * 4, 0x11220000 + i * 0x100 + k);
    }
    vm_write32(0x9000, 0xAABBCCDD);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000, 0x9000, 0, 0, 0) == CELL_SPURS_TASK_ERROR_NULL_POINTER);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x100001000ull, 0x9000, 0x9100, 0, 0) == 0x8041090Du);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000, ppu_vm_size - 3, 0x9100, 0, 0) == 0x8041090Du);
    assert(vm_read32(0x9000) == 0xAABBCCDD && vm_read32(0x1030) == 0);
    HANDLE creators[2];
    for (unsigned i = 0; i < 2; ++i) {
        creators[i] = CreateThread(NULL, 0, create_thread, (void*)(uintptr_t)i, 0, NULL);
        assert(creators[i]);
    }
    wait_event(dispatch_ready); SetEvent(allow_dispatch);
    for (unsigned i = 0; i < 2; ++i) { wait_event(creators[i]); CloseHandle(creators[i]); }
    wait_event(leaf_ready);
    assert(vm_read32(0x9000) == 0 && vm_read32(0x9004) == 0);
    SetEvent(allow_exit);
    assert(cellSpursJoinTask2(0x1000, 0, 0x9300) == 0);
    assert(cellSpursJoinTask2(0x4000, 0, 0x9304) == 0);
    assert(vm_read32(0x9300) == 0 && vm_read32(0x9304) == 0);
    puts("PASS: Task2 two concurrent real HLE creates/async leaves/joins retain explicit identity and arguments");
    assert((u32)cellSpursDestroyTaskset2(0) == CELL_SPURS_TASK_ERROR_NULL_POINTER);
    assert(cellSpursDestroyTaskset2(0x1000) == 0); /* stub only, no teardown claim */
    puts("PASS: Task2 behavior fixture completed (Destroy remains a compatibility stub)");
    /* Detached workers can still be retiring; keep guest storage until exit. */
    return 0;
}
