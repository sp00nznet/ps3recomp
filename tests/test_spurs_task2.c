/* Real Task2 HLE, BE layout builder, async ELF dispatch, context builder and
 * coherence. Only unrelated policy/job entry points are
 * stubbed. LV2 event flags are real; failure wrappers are test-only.
 * Controlled unlock/dispatch boundaries make interleavings repeatable. */
#include "../runtime/platform/win32_compat.h"
#include "../runtime/spu/spu_coherency.h"
#include "../runtime/spu/spu_workload.h"
#include "../runtime/spu/spu_task2.h"
#include "../runtime/syscalls/sys_event.h"
#include <assert.h>
#include <stdatomic.h>
static void fixture_unlock(void);
static int fixture_dispatch(const uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t);
static void fixture_sleep(unsigned);
#define spu_lockline_unlock fixture_unlock
#define spu_workload_dispatch_task2 fixture_dispatch
#define Sleep fixture_sleep
#define sys_event_flag_create_host fixture_event_create
#define sys_event_flag_destroy_host fixture_event_destroy
#define sys_event_flag_set_host fixture_event_set
#define sys_event_flag_clear_host fixture_event_clear
#include "../libs/spurs/cellSpurs.c"
#undef sys_event_flag_create_host
#undef sys_event_flag_destroy_host
#undef sys_event_flag_set_host
#undef sys_event_flag_clear_host
#undef Sleep
#undef spu_workload_dispatch_task2
#undef spu_lockline_unlock

uint8_t* vm_base;
uint32_t ppu_vm_size = 0x200000;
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
int spu_run_spurs_job_owned(spu_lifted_entry_fn f, int i, uint32_t a, uint32_t s, uint32_t owner)
{ (void)owner; return spu_run_spurs_job(f,i,a,s); }
int spu_run_with_halt(void (*f)(spu_context*), spu_context* c) { f(c); return 0; }
int spurs_run_taskset_policy_probe(uint32_t a,uint32_t b,uint32_t c,uint64_t d,
                                   uint32_t e,uint8_t* ls,uint32_t f)
{ (void)a;(void)b;(void)c;(void)d;(void)e;(void)ls;(void)f; return -1; }
void tsp_spu_func_00000A00(spu_context* c) { (void)c; }
/* Windows exports retain unrelated cellSpurs entry points at link time. */
void spurs_policy_release_instance(uint32_t ea) { (void)ea; abort(); }
int spurs_policy_release_workload(uint32_t ea, uint32_t id) { (void)ea; (void)id; abort(); }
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
void spu_ch_wake(spu_context* c) { (void)c; } /* no SPU instruction waits here */
/* Windows retains unrelated exported queue operations from sys_event.c. */
void ydkj_release_pending_threads(void) { abort(); }
void ppu_thread_note_block(uint64_t tid) { (void)tid; abort(); }
void ppu_dump_guest_stack(ppu_context* c, const char* s) { (void)c; (void)s; abort(); }
int spu_dispatch_frame_by_queue(uint32_t a, uint32_t b) { (void)a; (void)b; abort(); }
uint32_t g_spu_pending_evt[3];
int g_spu_pending_evt_valid;
int64_t lv2_usec_deadline(uint64_t t) { (void)t; abort(); }
int lv2_deadline_passed(int64_t t) { (void)t; abort(); }
extern int64_t sys_event_flag_create_host(uint32_t,uint64_t);
extern int64_t sys_event_flag_destroy_host(uint32_t);
extern int64_t sys_event_flag_set_host(uint32_t,uint64_t);
extern int64_t sys_event_flag_clear_host(uint32_t,uint64_t);
static unsigned flags_live, flag_calls, flag_fail;
static uint32_t last_flag_set;
static uint64_t last_flag_bits;
int64_t fixture_event_set(uint32_t id, uint64_t bits)
{ last_flag_set=id; last_flag_bits=bits; return sys_event_flag_set_host(id,bits); }
int64_t fixture_event_clear(uint32_t id, uint64_t mask)
{ return sys_event_flag_clear_host(id,mask); }
int64_t fixture_event_create(uint32_t out, uint64_t pattern)
{ if (++flag_calls == flag_fail) return -1; int64_t rc=sys_event_flag_create_host(out,pattern); if (!rc) ++flags_live; return rc; }
int64_t fixture_event_destroy(uint32_t id)
{ assert(id && flags_live); int64_t rc=sys_event_flag_destroy_host(id); assert(!rc); --flags_live; return rc; }

#ifdef _MSC_VER
#define TLS __declspec(thread)
#else
#define TLS _Thread_local
#endif
static TLS int join_hook, in_join;
static HANDLE checked, allow_dispatch, dispatch_ready, leaf_ready, allow_exit;
static atomic_uint dispatch_count, leaf_count;
static int dispatch_gate = 1;
int task2_fault_stage;
int task2_test_fail(int stage) { return task2_fault_stage == stage; }
static void wait_event(HANDLE h) { assert(WaitForSingleObject(h, 5000) == WAIT_OBJECT_0); }
static void fixture_sleep(unsigned ms) { assert(!in_join && "Join must never poll Sleep"); Sleep(ms); }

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
    if (!dispatch_gate) return spu_workload_dispatch_task2(image, size, args, taskset, id);
    assert(id == 0);
    /* Both PPU creators finish preparing before either starts a worker. */
    atomic_fetch_add(&dispatch_count, 1);
    assert(g_ydkj_real_taskset_ea == 0 && g_ydkj_real_taskid == 77);
    return spu_workload_dispatch_task2(image, size, args, taskset, id);
}
/* Production mailbox delivery shares the same instance bindings and real LV2
 * queues as HLE. Only the unused non-SPURS group branch is stubbed. */
typedef struct { struct { uint32_t spup, queue; } evt_bind[64]; int evt_bind_n; } spu_thread_t;
typedef struct { uint32_t user_event_ports[64]; } spu_group_t;
static spu_thread_t* spu_find_thread(uint32_t id) { (void)id; abort(); return NULL; }
static spu_group_t* spu_find_group(uint32_t id) { (void)id; abort(); return NULL; }
#include "task2_delivery_under_test.inc"
static uint32_t owner_queues[2];
static void leaf(spu_context* ctx)
{
    uint32_t ts = spu_ls_read32(ctx, 0x27BC);
    assert(ts == 0x1000 || ts == 0x4000);
    unsigned i = ts == 0x1000 ? 0 : 1;
    assert(spu_ls_read32(ctx, 0x27D4) == 0);
    for (unsigned k = 0; k < 4; ++k)
        assert(ctx->gpr[3]._u32[k] == 0x11220000u + i * 0x100 + k);
    assert(spu_ls_read32(ctx, 0x1C4) == (i ? 0xC000u : 0xB000u));
    assert(ctx->spurs_ea == (i ? 0xC000u : 0xB000u));
    spu_channel_write(&ctx->ch_out_mbox, 0x12340000u + i);
    assert(spu_deliver_user_event(ctx, (5u << 24) | 0x123u) == 1);
    assert(ctx->ch_in_mbox.count == 1 && spu_channel_read(&ctx->ch_in_mbox) == CELL_OK);

    assert(vm_read32(ts + CSTS_TASKINFO + TI_LS_PATTERN) == 0);
    /* Existing PM gives each host task a full LS; guest TaskInfo still keeps
     * the original BinInfo pattern. These are deliberately different fields. */
    assert(spu_ls_read32(ctx, 0x27A0) == UINT32_MAX);
    if (atomic_fetch_add(&leaf_count, 1) == 1) SetEvent(leaf_ready);
    wait_event(allow_exit);
    spu_ls_write32(ctx, 0x2FD0, 0x12340000u + i);
}
static DWORD WINAPI create_thread(void* opaque)
{
    unsigned i = (unsigned)(uintptr_t)opaque;
    if (atomic_fetch_add(&dispatch_count, 1) == 1) SetEvent(dispatch_ready);
    wait_event(allow_dispatch);
    assert(cellSpursCreateTask2WithBinInfo(i ? 0x4000 : 0x1000,
        0x9000 + i * 4, 0x9100 + i * 0x20, 0x9200 + i * 0x10, 0, 0, 0) == CELL_OK);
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
    assert((u32)cellSpursJoinTask2(0x1000, 128, 0x9300) == CELL_SPURS_TASK_ERROR_INVAL);
    assert((u32)cellSpursJoinTask2(0x100001000ull, 0, 0x9300) == 0x8041090Du);
    assert((u32)cellSpursJoinTask2(0x1000, 0, ppu_vm_size - 3) == 0x8041090Du);
    /* Deterministic no-lost-wake test: no helper thread or timing assumption. */
    spu_taskset2_set_exit(0x1000, 7, 0, 0);
    in_join = 1; join_hook = 1;
    assert(cellSpursJoinTask2(0x1000, 7, 0x9300) == CELL_OK);
    in_join = 0;
    assert(vm_read32(0x9300) == 0x89ABCDEF);
    assert(last_flag_set==vm_read32(0x1000+CSTS_EVENT_FLAG_ID1) && last_flag_bits==(1ull<<7));
    assert(vm_read8(0x1000 + 0x1980 + 7 * 16 + 15) == 0);
    assert((u32)cellSpursJoinTask2(0x1000, 7, 0x9300) == CELL_SPURS_TASK_ERROR_STAT);
    assert((u32)cellSpursJoinTask2(0x1000, 7, 0) == CELL_SPURS_TASK_ERROR_NULL_POINTER);
    puts("PASS: Task2 exit between predicate and wait is latched; repeated Join rejected");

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
    vm_write32(0x9304, 0xABABABAB);
    assert((u32)cellSpursJoinTask2(0x1000,7,0x9304)==CELL_SPURS_TASK_ERROR_STAT);
    assert(vm_read32(0x9304)==0xABABABAB);
    spu_lockline_lock(); spu_coh_notify_write(0x1000+0x1980+7*16); spu_lockline_unlock();
    assert(WaitForSingleObject(thread,0)==WAIT_TIMEOUT);
    uint32_t rec = 0x1000 + 0x1980 + 7 * 16;
    spu_lockline_lock();
    vm_base[rec + 8] = 0x12; vm_base[rec + 9] = 0x34;
    vm_base[rec + 10] = 0x56; vm_base[rec + 11] = 0x78; vm_base[rec + 15] = 2;
    spu_coh_notify_write(rec); spu_lockline_unlock();
    wait_event(thread); CloseHandle(thread);
    assert(vm_read32(0x9300) == 0x12345678);
    vm_write8(rec + 14, 1); vm_write32(0x9300, 0xAABBCCDD);
    assert((u32)cellSpursJoinTask2(0x1000, 7, 0x9300) == CELL_SPURS_TASK_ERROR_STAT);
    assert(vm_read32(0x9300) == 0xAABBCCDD);
    puts("PASS: Task2 blocking coherent-store wake and invalid-record output preservation");
}
static HANDLE simple_gate;
static atomic_uint simple_entries;
static HANDLE early_published, early_return;
static atomic_uint early_entries, early_join_done;
static DWORD WINAPI early_join(void* unused)
{
    (void)unused;
    in_join=1; join_hook=2;
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
    assert(vm_read32(0x9300)==0x87654321u);
    atomic_store(&early_join_done,1);
    in_join=0;
    return 0;
}
static void early_leaf(spu_context* ctx)
{
    atomic_fetch_add(&early_entries,1);
    /* A guest completion must survive the worker's later LS exit value. */
    spu_taskset2_set_exit(0x1000,0,1,0x87654321u);
    SetEvent(early_published);
    wait_event(early_return);
    spu_ls_write32(ctx,0x2FD0,0xBAD0BAD0);
}
static void simple_leaf(spu_context* ctx)
{
    assert(spu_ls_read32(ctx,0x27BC)==0x1000);
    unsigned id=spu_ls_read32(ctx,0x27D4);
    assert(id<128);
    atomic_fetch_add(&simple_entries,1);
    wait_event(simple_gate);
    spu_ls_write32(ctx,0x2FD0,0xABC00000u+id);
}
static s32 create_simple(void)
{ return cellSpursCreateTask2WithBinInfo(0x1000,0x9000,0x9100,0,0,0,0); }
static void parameter_leaf(spu_context* ctx)
{
    assert(spu_ls_read32(ctx,0x300C)==0x24681357u);
    spu_ls_write32(ctx,0x2FD0,0x13572468u);
}
static void lifecycle_tests(void)
{
    dispatch_gate=0;
    simple_gate=CreateEvent(NULL,TRUE,TRUE,NULL); assert(simple_gate);
    memcpy(vm_base+0x11000,vm_base+0x10000,100); vm_base[0x11054]=0x5a;
    spu_workload_register_img(spu_workload_fingerprint(vm_base+0x11000,100),simple_leaf,98,"Task2 lifecycle");
    vm_write64(0x9100,0x11000);
    vm_write32(0x9000,0xDEAD1234);
    uint8_t before[0x2900]; memcpy(before,vm_base+0x1000,sizeof before);
    vm_base[0x11054]^=1;
    assert((u32)create_simple()==CELL_SPURS_TASK_ERROR_NOSYS);
    vm_base[0x11054]^=1;
    assert(!memcmp(before,vm_base+0x1000,sizeof before));
    for (int stage=1; stage<=4; ++stage) {
        task2_fault_stage=stage;
        assert((u32)create_simple()==(stage==3?CELL_SPURS_TASK_ERROR_AGAIN:stage==4?0x80410907u:CELL_SPURS_TASK_ERROR_NOMEM));
        assert(vm_read32(0x9000)==0xDEAD1234);
        assert(!memcmp(before,vm_base+0x1000,sizeof before));
        assert(!spu_taskset2_busy(0x1000,128));
    }
    task2_fault_stage=0;
    /* The Attribute2 entry must share the same explicit-identity transaction,
     * including rollback, instead of entering legacy CreateTask globals. */
    assert(cellSpursCreateTask2((CellSpursTaskset*)0x1000,0x9000,0x11000,0,0)==0);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0 && vm_read32(0x9300)==0xABC00000u);
    memset(vm_base+0xA400,0,0x100);
    vm_write32(0xA404,0x5000); vm_write64(0xA408,0x18000);
    vm_write32(0xA410,0x00010000);
    assert(cellSpursCreateTask2((CellSpursTaskset*)0x1000,0x9000,0x11000,0,0xA400)==0);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
    memcpy(before,vm_base+0x1000,sizeof before);
    task2_fault_stage=3;
    vm_write32(0x9000,0xDEAD1234);
    assert((u32)cellSpursCreateTask2((CellSpursTaskset*)0x1000,0x9000,0x11000,0,0xA400)==CELL_SPURS_TASK_ERROR_AGAIN);
    assert(!memcmp(before,vm_base+0x1000,sizeof before) && vm_read32(0x9000)==0xDEAD1234);
    task2_fault_stage=0;
    vm_write32(0xA400,1);
    assert((u32)cellSpursCreateTask2((CellSpursTaskset*)0x1000,0x9000,0x11000,0,0xA400)==CELL_SPURS_TASK_ERROR_INVAL);
    memcpy(vm_base+0x16000,vm_base+0x11000,100);
    vm_write32(0x16054,0x64646464); vm_write32(0x16060,0);
    spu_workload_register_img_masked(spu_workload_fingerprint(vm_base+0x16000,100),
                                    parameter_leaf,96,"Task2 parameter data",100,96,4);
    vm_write32(0x16060,0x24681357);
    assert(cellSpursCreateTask2((CellSpursTaskset*)0x1000,0x9000,0x16000,0,0)==0);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0 && vm_read32(0x9300)==0x13572468u);
    vm_write32(0x16054,0x64646465);
    assert((u32)cellSpursCreateTask2((CellSpursTaskset*)0x1000,0x9000,0x16000,0,0)==CELL_SPURS_TASK_ERROR_NOSYS);
    memcpy(before,vm_base+0x1000,sizeof before);
    atomic_store(&simple_entries,0);
    puts("PASS: Task2 Attribute2 entry shares rollback and masked lookup preserves parameter data while rejecting other changes");
    /* Valid outer ELF sizing, invalid segment for the real loader. */
    vm_write32(0x11000+72,8);
    spu_workload_register_img(spu_workload_fingerprint(vm_base+0x11000,100),simple_leaf,98,"Task2 bad segment");
    assert((u32)create_simple()==0x80410907u);
    assert(!memcmp(before,vm_base+0x1000,sizeof before));
    vm_write32(0x11000+72,16);
    puts("PASS: Task2 missing lift, job/LS allocation, ELF load and submission rollback preserve all guest state/output");

    ResetEvent(simple_gate);
    assert(create_simple()==0 && vm_read32(0x9000)==0);
    assert((u32)cellSpursDestroyTaskset2(0x1000)==CELL_SPURS_TASK_ERROR_BUSY);
    SetEvent(simple_gate);
    /* Even exited tasks retain IDs until consumed by Join. */
    for (unsigned i=1; i<128; ++i) {
        assert(create_simple()==0); assert(vm_read32(0x9000)==i);
    }
    vm_write32(0x9000,0xDEAD1234);
    assert((u32)create_simple()==CELL_SPURS_TASK_ERROR_AGAIN);
    assert(vm_read32(0x9000)==0xDEAD1234);
    assert((u32)cellSpursDestroyTaskset2(0x1000)==CELL_SPURS_TASK_ERROR_BUSY);
    for (unsigned i=0; i<128; ++i) {
        assert(cellSpursJoinTask2(0x1000,i,0x9300)==0);
        assert(vm_read32(0x9300)==0xABC00000u+i);
        assert((u32)cellSpursJoinTask2(0x1000,i,0x9300)==CELL_SPURS_TASK_ERROR_STAT);
    }
    assert(atomic_load(&simple_entries)==128);
    assert(vm_read8(0x1071)==0 && vm_read32(0x1030)==0);
    assert(create_simple()==0 && vm_read32(0x9000)==0);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
    puts("PASS: Task2 128 live IDs/exhaustion/consuming Join/reuse and nonzero exit codes");

    early_published=CreateEvent(NULL,TRUE,FALSE,NULL);
    early_return=CreateEvent(NULL,TRUE,FALSE,NULL);
    assert(early_published && early_return);
    memcpy(vm_base+0x15000,vm_base+0x11000,100); vm_base[0x15054]=0x75;
    spu_workload_register_img(spu_workload_fingerprint(vm_base+0x15000,100),early_leaf,97,"Task2 early guest exit");
    vm_write64(0x9100,0x15000);
    assert(create_simple()==0); wait_event(early_published);
    ResetEvent(checked);
    HANDLE joiner=CreateThread(NULL,0,early_join,NULL,0,NULL); assert(joiner);
    wait_event(checked);
    assert(!atomic_load(&early_join_done));
    assert((u32)cellSpursDestroyTaskset2(0x1000)==CELL_SPURS_TASK_ERROR_BUSY);
    SetEvent(early_return); wait_event(joiner); CloseHandle(joiner);
    assert(atomic_load(&early_join_done));
    /* Simulate an SPU Join and creation at the same ID while the old host
     * worker is still returning. The replacement must execute exactly once. */
    ResetEvent(early_published); ResetEvent(early_return);
    assert(create_simple()==0); wait_event(early_published);
    spu_lockline_lock();
    memset(vm_base+0x2980,0,16); spu_coh_notify_write(0x2980);
    spu_lockline_unlock();
    unsigned previous=atomic_load(&simple_entries);
    spurs_taskset_add_task(0x1000,0,0x11004,0,NULL,NULL);
    spu_taskset2_set_exit(0x1000,0,0,0);
    SetEvent(early_return);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
    assert(vm_read32(0x9300)==0xABC00000u);
    assert(atomic_load(&simple_entries)==previous+1 && atomic_load(&early_entries)==2);
    vm_write64(0x9100,0x11000);
    CloseHandle(early_published); CloseHandle(early_return);
    puts("PASS: Task2 early guest completion preserves code, delays PPU Join and protects SPU ID reuse from old host retirement");

    memset(vm_base+0xA000,0xCC,0x210);
    assert(_cellSpursTasksetAttribute2Initialize(0xA000,0)==0);
    assert(vm_read8(0xA1FF)==0 && vm_read8(0xA200)==0xCC);
    assert(vm_read8(0xA010)==1 && vm_read32(0xA018)==8);
    assert(cellSpursDestroyTaskset2(0x1000)==0);
    assert((u32)cellSpursDestroyTaskset2(0x1000)==CELL_SPURS_TASK_ERROR_INVAL);
    assert(!spu_taskset2_known(0x1000) && flags_live==2);
    memcpy(before,vm_base+0x1000,sizeof before);
    for (unsigned stage=1; stage<=2; ++stage) {
        flag_fail=flag_calls+stage;
        assert((u32)cellSpursCreateTaskset2((CellSpurs*)0xB000,(CellSpursTaskset*)0x1000,0)==CELL_SPURS_TASK_ERROR_AGAIN);
        assert(!spu_taskset2_known(0x1000) && flags_live==2);
        assert(!memcmp(before,vm_base+0x1000,sizeof before));
    }
    flag_fail=0;
    for (unsigned i=0; i<40; ++i) {
        assert(cellSpursCreateTaskset2((CellSpurs*)0xB000,(CellSpursTaskset*)0x1000,0)==0);
        assert(flags_live==4);
        assert((u32)cellSpursCreateTaskset2((CellSpurs*)0xB000,(CellSpursTaskset*)0x1000,0)==CELL_SPURS_TASK_ERROR_BUSY);
        assert(create_simple()==0 && vm_read32(0x9000)==0);
        assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
        assert(cellSpursDestroyTaskset2(0x1000)==0);
        assert(flags_live==2 && !spu_taskset2_known(0x1000));
    }
    /* A name buffer and encoded context/LS block count use the real ABI. */
    vm_write32(0xA020,0x12000);
    assert(cellSpursCreateTaskset2((CellSpurs*)0xB000,(CellSpursTaskset*)0x1000,0xA000)==0);
    memset(vm_base+0x14000,'N',40); vm_write8(0x14028,0);
    vm_write32(0x9108,0x5000); vm_write32(0x9110,0x00010000);
    assert(cellSpursCreateTask2WithBinInfo(0x1000,0x9000,0x9100,0,0x18000,0x14000,0)==0);
    assert(vm_read32(0x1000+CSTS_TASKINFO+TI_CONTEXT+4)==(0x18000|9));
    assert(vm_read32(0x1000+CSTS_TASKINFO+TI_LS_PATTERN)==0x00010000);
    assert(vm_read8(0x12000)=='N' && vm_read8(0x1201e)=='N' && vm_read8(0x1201f)==0);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0 && vm_read8(0x12000)==0);
    vm_write32(0x9000,0xDEAD1234);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000,0x9000,0x9100,0,0,0,1)==CELL_SPURS_TASK_ERROR_INVAL);
    vm_write32(0x910C,1); assert((u32)create_simple()==CELL_SPURS_TASK_ERROR_INVAL); vm_write32(0x910C,0);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000,0x9000,0x9100,0,0x18001,0,0)==CELL_SPURS_TASK_ERROR_ALIGN);
    vm_write32(0x9110,0x80000000);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000,0x9000,0x9100,0,0x18000,0,0)==CELL_SPURS_TASK_ERROR_INVAL);
    assert(vm_read32(0x9000)==0xDEAD1234);
    vm_write32(0x9110,0); vm_write32(0x9108,0);

    /* Guest-created Task2 follows the real committed-line scheduler. A
     * waiting SPU names a different taskset and task in the exit record. */
    extern void spu_taskset_line_committed(uint32_t);
    spurs_taskset_add_task(0x1000,0,0x11004,0,NULL,NULL);
    spu_taskset2_set_exit(0x1000,0,0,0);
    vm_write8(0x1071,1);
    spu_taskset_line_committed(0x1000);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
    /* Task1 on a Taskset2 reserves its ID before publishing ready bits. */
    extern void spu_taskset_mark_running(uint32_t, uint32_t);
    unsigned legacy_before=atomic_load(&simple_entries);
    spu_taskset_mark_running(0x1000,0);
    spurs_taskset_add_task(0x1000,0,0x11000,0,NULL,NULL);
    spu_taskset2_set_exit(0x1000,0,0,0);
    spu_taskset_line_committed(0x1000);
    assert(atomic_load(&simple_entries)==legacy_before);
    assert(spu_workload_dispatch_task(vm_base+0x11000,100,0,0x1000,0)==1);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
    assert(atomic_load(&simple_entries)==legacy_before+1);
    uint32_t legacy_ts=g_ydkj_real_taskset_ea, legacy_id=g_ydkj_real_taskid;
    g_ydkj_real_taskset_ea=0;
    assert(cellSpursCreateTask((CellSpursTaskset*)0x1000,(CellSpursTaskId*)0x9000,
                             (void*)0x11000,NULL,0,0,0)==0);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0);
    assert(atomic_load(&simple_entries)==legacy_before+2);
    g_ydkj_real_taskset_ea=legacy_ts; g_ydkj_real_taskid=legacy_id;
    /* A standalone exit publication proves signal routing without timing. */
    vm_write32(0x2984,0x4003); vm_write8(0x298e,2);
    spu_taskset2_set_exit(0x1000,0,1,0x55);
    assert(vm_read8(0x4000+CSTS_SIGNALLED)&0x10);
    vm_write8(0x298e,0); vm_write64(0x2980,0);
    assert(cellSpursJoinTask2(0x1000,0,0x9300)==0 && vm_read32(0x9300)==0x55);
    /* A guest-created task with no lift aborts and remains joinable. */
    vm_base[0x11054]^=2;
    spurs_taskset_add_task(0x1000,0,0x11004,0,NULL,NULL);
    spu_taskset2_set_exit(0x1000,0,0,0); vm_write8(0x1071,1);
    spu_taskset_line_committed(0x1000); vm_base[0x11054]^=2;
    vm_write32(0x9300,0xBAD01234);
    assert((u32)cellSpursJoinTask2(0x1000,0,0x9300)==0x80410920u);
    assert(vm_read32(0x9300)==0xBAD01234);
    assert(cellSpursDestroyTaskset2(0x1000)==0);
    /* More simultaneously registered objects than the old 16-entry table. */
    for (unsigned i=0;i<40;++i)
        assert(cellSpursCreateTaskset2((CellSpurs*)0xB000,(CellSpursTaskset*)(uintptr_t)(0x30000+0x3000*i),0)==0);
    for (unsigned i=0;i<40;++i) assert(cellSpursDestroyTaskset2(0x30000+0x3000*i)==0);
    assert(flags_live==2);
    puts("PASS: Task2 name/context ABI, reserved inputs, guest-created tasks, SPU waiter routing, abort and 40 simultaneous tasksets");
    assert(cellSpursDestroyTaskset2(0x4000)==0 && flags_live==0);
    CloseHandle(simple_gate);
    puts("PASS: Taskset2 512-byte attribute ABI, event allocation rollback and 40 full create/run/join/destroy cycles");
}
int main(int argc, char** argv)
{
    (void)argv;
    vm_base = calloc(1, ppu_vm_size); assert(vm_base);
#if !defined(PS3RECOMP_SPURS_TASK2) || !PS3RECOMP_SPURS_TASK2
    vm_base[0x8080] = 0xA5;
    assert(_cellSpursTasksetAttribute2Initialize(0x8000, 1) == 0);
    assert(vm_base[0x8080] == 0xA5);
    s_inst[0].ea = 0xB000;
    assert(cellSpursCreateTaskset2((CellSpurs*)0xB000, (CellSpursTaskset*)0x1000, 0) == 0);
    assert(!spu_taskset2_known(0x1000));
    spu_taskset2_set_exit(0x1000, 0, 1, 0x12345678);
    assert(vm_read32(0x2988) == 0x12345678 && vm_base[0x298F] == 2);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000,0,0,0,0,0,0) == CELL_SPURS_TASK_ERROR_NOSYS);
    assert((u32)cellSpursJoinTask2(0x1000,0,0) == CELL_SPURS_TASK_ERROR_NOSYS);
    assert((u32)cellSpursDestroyTaskset2(0x1000) == CELL_SPURS_TASK_ERROR_NOSYS);
    free(vm_base);
    return 0;
#endif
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
    for (unsigned i = 0; i < 2; ++i) {
        owner_queues[i] = sys_event_queue_create_direct(0, 4); assert(owner_queues[i]);
        vm_base[0x9400] = 5;
        assert(cellSpursAttachLv2EventQueue((CellSpurs*)(uintptr_t)(i ? 0xC000 : 0xB000),
            owner_queues[i], (u8*)0x9400, 0) == CELL_OK);
    }
    make_elf();
    for (unsigned i = 0; i < 2; ++i) {
        vm_write64(0x9100 + i * 0x20, 0x10000);
        vm_write32(0x9110 + i * 0x20, 0xF1230000 + i);
        for (unsigned k = 0; k < 4; ++k)
            vm_write32(0x9200 + i * 0x10 + k * 4, 0x11220000 + i * 0x100 + k);
    }
    vm_write32(0x9000, 0xAABBCCDD);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000, 0x9000, 0, 0, 0, 0, 0) == CELL_SPURS_TASK_ERROR_NULL_POINTER);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x100001000ull, 0x9000, 0x9100, 0, 0, 0, 0) == 0x8041090Du);
    assert((u32)cellSpursCreateTask2WithBinInfo(0x1000, ppu_vm_size - 3, 0x9100, 0, 0, 0, 0) == 0x8041090Du);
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
    assert(vm_read32(0x9300) == 0x12340000 && vm_read32(0x9304) == 0x12340001);
    puts("PASS: Task2 two concurrent real HLE creates/async leaves/joins retain explicit identity and arguments");
    for (unsigned i = 0; i < 2; ++i) {
        ppu_context call = {0}; call.gpr[3] = owner_queues[i]; call.gpr[4] = 0x9500;
        call.gpr[5] = 4; call.gpr[6] = 0x9400;
        assert(sys_event_queue_tryreceive(&call) == CELL_OK && vm_read32(0x9400) == 1);
        assert(vm_read64(0x9500) == 0xFFFFFFFF53505501ull);
        assert(vm_read64(0x9518) == 0x12340000u + i);
        assert(cellSpursDetachLv2EventQueue((CellSpurs*)(uintptr_t)(i ? 0xC000 : 0xB000), 5) == CELL_OK);
        call.gpr[4] = SYS_EVENT_QUEUE_DESTROY_FORCE;
        assert(sys_event_queue_destroy(&call) == CELL_OK);
    }
    puts("PASS: Task2 captured owners route same-port mailboxes to distinct real LV2 queues through Join");

    assert((u32)cellSpursDestroyTaskset2(0) == CELL_SPURS_TASK_ERROR_NULL_POINTER);
    lifecycle_tests();
    puts("PASS: Task2 behavior fixture completed (Destroy releases registration and resources)");
    CloseHandle(checked); CloseHandle(allow_dispatch); CloseHandle(dispatch_ready);
    CloseHandle(leaf_ready); CloseHandle(allow_exit);
    free(vm_base); vm_base=NULL;
    return 0;
}
