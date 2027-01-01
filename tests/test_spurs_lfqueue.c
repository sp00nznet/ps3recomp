/* _cellSpursLFQueueInitialize and _cellSpursLFQueuePushBody against the SPU side
 * of the queue. take() and give_back() are what a consumer task does to the
 * queue's line (Starhawk's decompression task, LS 0x9CD8 and 0xA168). Also the
 * other object a whole instance can share, its event flag: both find a sleeping
 * task through the workload id its taskset was given. */
#include "../libs/spurs/cellSpurs.c"
#include <assert.h>
#include <pthread.h>

uint8_t* vm_base;
uint32_t ppu_vm_size = 0x20000;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi, g_barrier_sync_watch;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
unsigned long long ps3_ms_now(void) { return 0; }
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
void sys_event_queue_cancel_by_id(u32 id) { (void)id; }
void sys_event_queue_uncancel_by_id(u32 id) { (void)id; }
void (*g_rsx_main_release_hook)(uint32_t line);
void ydkj_wake_all_event_flags(void) {}
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }

enum { SPURS = 0x1000, TASKSET = 0x4000, Q = 0x8000, BUF = 0x8100, ENTRY = 0x9000, FLAG = 0xA000, SIZE = 32,
       DEPTH = 4, SPAN = 8, TASK = 5, GOT = 0, SLEEP = 1, RETRY = 2 };

static u32 ring_at(void) { return Q + (vm_read32(Q + 0x24) == 3 ? 0x04 : 0x30); }

static int take(u16 id, int resumed, u32* slot)
{
    spu_lockline_lock();
    const u32 ring = ef_r16(ring_at()), next = ef_r16(Q + 0x06);
    u32 read = (ring >> 10) & 31, back = (ring >> 5) & 31, wr = ring & 31;
    const u32 ready = (ef_r16(Q + 0x08) + SPAN - next) % SPAN, taking = (next + SPAN - ef_r16(Q + 0x00)) % SPAN;
    const u32 woken = (read + 30 - back) % 30;
    const int wait = resumed ? !ready || taking > 15 : ready <= woken || taking + woken > 15 || read != wr;
    if (!wait) {
        if (resumed) back = (back + 1) % 30;
        ef_w16(Q + 0x06, (u16)((next + 1) % SPAN));
        *slot = next;
    } else if (!resumed) {
        ef_w16(Q + 0x32 + 2 * (wr % 15), id);
        wr = (wr + 1) % 30;
    }
    ef_w16(ring_at(), (u16)(read << 10 | back << 5 | wr));
    ef_line_end(Q);
    return !wait ? GOT : resumed ? RETRY : SLEEP;
}

static void give_back(u32 slot)
{
    spu_lockline_lock();
    u32 done = ef_r16(Q + 0x00), gaps = ef_r16(Q + 0x02) | 0x8000u >> ((slot + SPAN - done) % SPAN);
    for (; gaps & 0x8000u; gaps = gaps << 1 & 0xFFFFu) done = (done + 1) % SPAN;
    ef_w16(Q + 0x00, (u16)done);
    ef_w16(Q + 0x02, (u16)gaps);
    ef_line_end(Q);
}

static u32 entry_at(u32 slot) { return vm_read32(BUF + (slot % DEPTH) * SIZE); }
static u32 push(u32 value, u32 blocking)
{
    vm_write32(ENTRY, value);
    vm_write32(ENTRY + SIZE - 4, ~value);
    return (u32)_cellSpursLFQueuePushBody(Q, ENTRY, blocking);
}
/* Was TASK of TASKSET signalled? Clears it, as the task's wake-up does. */
static int signalled(void)
{
    const u32 word = TASKSET + CSTS_SIGNALLED, bit = 0x80000000u >> TASK;
    spu_lockline_lock();
    const u32 v = vm_read32(word);
    if (v & bit) ef_w32(word, v & ~bit);
    ef_line_end(word);
    return (v & bit) != 0;
}

#define COUNT 20000u
static void* consumer(void* arg)
{
    const u16 id = *(const u16*)arg;
    for (u32 want = 0; want < COUNT; want++) {
        u32 slot = 0;
        int rc = take(id, 0, &slot);
        if (rc == SLEEP) {
            while (!signalled()) sched_yield();
            while ((rc = take(id, 1, &slot)) == RETRY) sched_yield();
        }
        assert(rc == GOT && entry_at(slot) == want);
        assert(vm_read32(BUF + (slot % DEPTH) * SIZE + SIZE - 4) == ~want);
        give_back(slot);
    }
    return NULL;
}

static void check(u64 owner, u32 direction, u16 id)
{
    u32 slot = 99;
    assert(_cellSpursLFQueueInitialize(owner, Q, BUF, SIZE, DEPTH, direction) == CELL_OK);
    assert(vm_read32(Q + 0x24) == direction && vm_read32(Q + 0x10) == SIZE && vm_read32(Q + 0x14) == DEPTH);
    assert(vm_read64(Q + 0x18) == (BUF | (direction == 3)) && vm_read64(Q + 0x70) == owner);

    /* An empty queue takes exactly DEPTH entries; a full one refuses. */
    for (u32 i = 0; i < DEPTH; i++) assert(push(100 + i, 0) == CELL_OK);
    assert(push(999, 0) == CELL_SPURS_TASK_ERROR_AGAIN);
    for (u32 i = 0; i < DEPTH; i++) {
        assert(take(id, 0, &slot) == GOT && slot == i && entry_at(slot) == 100 + i);
        give_back(slot);
    }
    /* A task asleep on it is woken by the next push, once. */
    assert(take(id, 0, &slot) == SLEEP && !signalled());
    assert(push(200, 0) == CELL_OK && signalled());
    assert(push(201, 0) == CELL_OK && !signalled());
    assert(take(id, 1, &slot) == GOT && entry_at(slot) == 200);
    give_back(slot);
    assert(take(id, 0, &slot) == GOT && entry_at(slot) == 201);
    give_back(slot);

    /* An SPU task holds the slot before ours: nothing is ready until it is done. */
    const u16 held = vm_read16(Q + 0x0E), done = vm_read16(Q + 0x08);
    vm_write16(Q + 0x0E, (u16)((held + 1) % SPAN));
    assert(push(300, 0) == CELL_OK);
    assert(vm_read16(Q + 0x08) == done && vm_read16(Q + 0x0A) == 0x4000u);

    assert(_cellSpursLFQueueInitialize(owner, Q, BUF, SIZE, DEPTH, direction) == CELL_OK);
    pthread_t t;
    assert(!pthread_create(&t, NULL, consumer, &id));
    for (u32 i = 0; i < COUNT; i++) assert(push(i, 1) == CELL_OK);
    pthread_join(t, NULL);
}

int main(void)
{
    vm_base = calloc(1, ppu_vm_size);
    assert(vm_base);
    /* A taskset is a workload of its instance, and leaves the ids workloads get alone. */
    assert(cellSpursInitialize((CellSpurs*)SPURS, 1, 0, 0, 0) == CELL_OK);
    assert(cellSpursCreateTaskset((CellSpurs*)SPURS, (CellSpursTaskset*)TASKSET, 0, NULL, 1) == CELL_OK);
    const u32 wid = vm_read32(TASKSET + CSTS_WID);
    assert(wid == 15 && vm_read64(SPURS + wkl_info_off(wid) + 8) == TASKSET);
    assert(cellSpursAddWorkload((CellSpurs*)SPURS, (u32*)0x9100, (void*)0x9200, 16, 0, NULL, 1, 1) == CELL_OK);
    assert(vm_read32(0x9100) == 0);
    static uint8_t ls[256 * 1024];                  /* what the task signs in with */
    spurs_pm_build_context(ls, TASKSET, TASK, 0, 0);
    assert(ls[0x1DF] == wid && !ls[0x1DE] && ls[0x27D7] == TASK);

    check(SPURS | 1, 3, (u16)(wid << 8 | TASK));   /* owned by the instance, any to any */
    check(TASKSET, 2, (u16)(wid << 8 | TASK));     /* owned by the taskset, PPU to SPU */

    for (int shared = 0; shared < 2; shared++) {
        assert(_cellSpursEventFlagInitialize((void*)SPURS, shared ? NULL : (void*)TASKSET,
                                             (CellSpursEventFlag*)FLAG, 0, 2) == CELL_OK);
        vm_write16(FLAG + EF_SPU_USED_SLOTS, 0x8000);      /* a task waits for bit 2 or 0 */
        vm_write16(FLAG + EF_SPU_WAIT_MASK_ARR, 5);
        vm_write8(FLAG + EF_WAITING_TASK_ID, TASK);
        vm_write8(FLAG + EF_WAITING_WKL_ID, (uint8_t)wid);
        assert(cellSpursEventFlagSet((CellSpursEventFlag*)FLAG, 2) == CELL_OK && !signalled());
        assert(cellSpursEventFlagSet((CellSpursEventFlag*)FLAG, 4) == CELL_OK && signalled());
    }

    assert(push(0, 0) == CELL_OK);
    assert((u32)_cellSpursLFQueuePushBody(0, ENTRY, 0) == CELL_SPURS_TASK_ERROR_NULL_POINTER);
    assert((u32)_cellSpursLFQueuePushBody(Q + 16, ENTRY, 0) == CELL_SPURS_TASK_ERROR_ALIGN);
    assert((u32)_cellSpursLFQueueInitialize(TASKSET, Q, BUF, SIZE, 0x8000, 2) == CELL_SPURS_TASK_ERROR_INVAL);
    assert(_cellSpursLFQueueInitialize(TASKSET, Q, BUF, SIZE, DEPTH, 1) == CELL_OK);
    assert(push(0, 0) == CELL_SPURS_TASK_ERROR_PERM);      /* SPU to PPU */
    vm_write32(Q + 0x2C, 0);
    assert(push(0, 0) == CELL_SPURS_TASK_ERROR_STAT);      /* never set up */
    assert(cellSpursJoinTaskset((CellSpursTaskset*)TASKSET) == CELL_OK && !s_workloads[wid].in_use);
    puts("PASS: LFQueue pushes reach an SPU consumer, wrap, refuse when full and wake the right task");
    return 0;
}
