/*
 * ps3recomp - Event queue and event flag syscalls (implementation)
 */

#include "sys_event.h"
#include "sys_ppu_thread.h"         /* ppu_thread_note_block */
#include "../ps3_log.h"
#include "sys_timer.h"             /* lv2_usec_deadline: sub-ms timed waits */
#include "../memory/vm.h"
#include "../spu/spu_workload.h"   /* spu_elf_image_size, spu_workload_dispatch_async */
#include <string.h>
#include <stdlib.h>               /* getenv */
#include "ps3emu/log_first.h"
#ifdef PS3_SYNC_TEST_HOOKS
extern int ps3_sync_test_hook(const char* point, uint32_t id);
#define EVT_TEST_HOOK(point, id) ((void)ps3_sync_test_hook((point), (id)))
#else
#define EVT_TEST_HOOK(point, id) ((void)0)
#endif

/* Recorded by sys_spu_thread_initialize (lv2_register.c): the SPURS kernel
 * context EA the title's SPU task runtime is dispatched against. */
uint32_t g_ydkj_spurs_ctx_ea = 0;
/* Optional title-set hook to run the real lifted SPURS kernel on an SPU thread. */
void (*g_spurs_kernel_hook)(uint32_t) = 0;

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_event_queue_info g_sys_event_queues[SYS_EVENT_QUEUE_MAX];
sys_event_port_info  g_sys_event_ports[SYS_EVENT_PORT_MAX];
sys_event_flag_info  g_sys_event_flags[SYS_EVENT_FLAG_MAX];

/* Table lock for allocation */
#ifdef _WIN32
static CRITICAL_SECTION s_evt_table_lock;
static INIT_ONCE        s_evt_table_lock_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK evt_table_lock_init(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&s_evt_table_lock);
    return TRUE;
}
#else
static pthread_mutex_t  s_evt_table_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static void evt_table_lock(void)
{
#ifdef _WIN32
    /* Host producers (cellAudio's thread, SPURS, SPU groups) take this lock too, so the
     * first use can race: initialise exactly once. */
    InitOnceExecuteOnce(&s_evt_table_lock_once, evt_table_lock_init, NULL, NULL);
    EnterCriticalSection(&s_evt_table_lock);
#else
    pthread_mutex_lock(&s_evt_table_lock);
#endif
}

static void evt_table_unlock(void)
{
#ifdef _WIN32
    LeaveCriticalSection(&s_evt_table_lock);
#else
    pthread_mutex_unlock(&s_evt_table_lock);
#endif
}

/* A queue slot is reusable only once no call is between its admission check
 * and its return. An operation pins the slot under the table lock; destroy
 * retires the queue, waits for the pins to drain, and only then destroys the
 * native lock and condition variable. Both arrays are guarded by the table
 * lock. */
static uint32_t s_evt_queue_pins[SYS_EVENT_QUEUE_MAX];
static int      s_evt_queue_retiring[SYS_EVENT_QUEUE_MAX];
/* Slot IDs are reusable. Persistent HLE bindings must also retain this
 * generation, which survives the queue struct's memset on recreation. */
static uint64_t s_evt_queue_generation[SYS_EVENT_QUEUE_MAX];

/* Table lock held. */
static int event_queue_pin_locked(uint32_t queue_id)
{
    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return 0;
    if (!g_sys_event_queues[queue_id - 1].active)
        return 0;
    s_evt_queue_pins[queue_id - 1]++;
    return 1;
}

static int event_queue_begin(uint32_t queue_id, sys_event_queue_info** out)
{
    evt_table_lock();
    const int pinned = event_queue_pin_locked(queue_id);
    evt_table_unlock();
    if (!pinned)
        return 0;
    EVT_TEST_HOOK("event.operation.pinned", queue_id);
    *out = &g_sys_event_queues[queue_id - 1];
    return 1;
}

uint64_t sys_event_queue_generation(uint32_t queue_id)
{
    evt_table_lock();
    uint64_t generation = 0;
    if (queue_id && queue_id <= SYS_EVENT_QUEUE_MAX &&
        g_sys_event_queues[queue_id - 1].active)
        generation = s_evt_queue_generation[queue_id - 1];
    evt_table_unlock();
    return generation;
}

static int event_queue_begin_generation(uint32_t id, uint64_t generation,
                                         sys_event_queue_info** out)
{
    evt_table_lock();
    const int pinned = id && id <= SYS_EVENT_QUEUE_MAX && generation &&
        s_evt_queue_generation[id - 1] == generation && event_queue_pin_locked(id);
    evt_table_unlock();
    if (!pinned) return 0;
    EVT_TEST_HOOK("event.operation.pinned", id);
    *out = &g_sys_event_queues[id - 1];
    return 1;
}

static void event_queue_end(uint32_t queue_id)
{
    evt_table_lock();
    s_evt_queue_pins[queue_id - 1]--;
    evt_table_unlock();
}

/* The caller holds a pin; destroy may have retired the queue since. */
static int event_queue_is_active(uint32_t queue_id)
{
    evt_table_lock();
    const int active = g_sys_event_queues[queue_id - 1].active;
    evt_table_unlock();
    return active;
}

static int event_queue_slot_free(int slot)
{
    return !g_sys_event_queues[slot].active && !s_evt_queue_retiring[slot];
}

static void event_queue_native_init(sys_event_queue_info* q, int slot)
{
    if (++s_evt_queue_generation[slot] == 0) ++s_evt_queue_generation[slot];
#ifdef _WIN32
    InitializeCriticalSection(&q->lock);
    InitializeConditionVariable(&q->not_empty);
#else
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->not_empty, NULL);
#endif
    EVT_TEST_HOOK("event.native_init", (uint32_t)(slot + 1));
}

static void event_queue_native_destroy(sys_event_queue_info* q, int slot)
{
#ifdef _WIN32
    DeleteCriticalSection(&q->lock);
#else
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->lock);
#endif
    EVT_TEST_HOOK("event.native_destroy", (uint32_t)(slot + 1));
}

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

/* Last event pushed to each queue, for EVT_RECV_KICK. */
static sys_event_t s_last_evt[SYS_EVENT_QUEUE_MAX];
static int s_have_last_evt[SYS_EVENT_QUEUE_MAX];

static uint64_t bswap64(uint64_t v)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    return ((v >> 56) & 0xFFULL) |
           ((v >> 40) & 0xFF00ULL) |
           ((v >> 24) & 0xFF0000ULL) |
           ((v >>  8) & 0xFF000000ULL) |
           ((v <<  8) & 0xFF00000000ULL) |
           ((v << 24) & 0xFF0000000000ULL) |
           ((v << 40) & 0xFF000000000000ULL) |
           ((v << 56) & 0xFF00000000000000ULL);
#else
    return v;
#endif
}

#ifdef _WIN32
/* Milliseconds left to a lv2_usec_deadline() deadline, rounded UP (a timed
 * receive must not return before the guest's timeout); 0 once it has passed. */
static DWORD evt_ms_until(int64_t deadline)
{
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    if (now.QuadPart >= deadline) return 0;
    const uint64_t left = (uint64_t)(deadline - now.QuadPart), q = (uint64_t)f.QuadPart;
    const uint64_t ms = (left / q) * 1000ull + ((left % q) * 1000ull + q - 1) / q;
    return ms >= (uint64_t)INFINITE ? (DWORD)(INFINITE - 1) : (DWORD)ms;
}
#endif

/* =========================================================================
 * EVENT QUEUES
 * ========================================================================= */

/* ---------------------------------------------------------------------------
 * sys_event_queue_create
 *
 * r3 = pointer to receive queue ID (u32*)
 * r4 = pointer to attribute struct
 * r5 = key (u64)
 * r6 = size (s32)
 * -----------------------------------------------------------------------*/
/* Create a queue directly, without a guest ppu_context.
 *
 * HLE libraries sometimes have to CREATE a queue rather than merely find one:
 * cellAudioCreateNotifyEventQueue hands the game back a queue id + key that the
 * game then blocks on. Without this the game receives on an id nothing ever
 * created and gets ESRCH forever -- YDKJ printed 1.7 MILLION "LIBAUDIO DROPOUT"
 * lines a run that way. Returns the queue id, or 0 if the table is full. */
uint32_t sys_event_queue_create_direct(uint64_t key, int32_t size)
{
    if (size <= 0 || size > SYS_EVENT_QUEUE_BUF_MAX)
        size = SYS_EVENT_QUEUE_BUF_MAX;

    evt_table_lock();
    int slot = -1;
    for (int i = 0; i < SYS_EVENT_QUEUE_MAX; i++) {
        if (event_queue_slot_free(i)) { slot = i; break; }
    }
    if (slot < 0) { evt_table_unlock(); return 0; }

    sys_event_queue_info* q = &g_sys_event_queues[slot];
    memset(q, 0, sizeof(*q));
    q->key      = key;
    q->capacity = size;
    q->type     = SYS_PPU_QUEUE;

    /* The waiter primitives MUST be initialised here too. memset+fields is
     * not enough: a zeroed CRITICAL_SECTION is not a valid one, and the
     * first EnterCriticalSection on it faults writing near offset 0x24 of a
     * null internal pointer -- which is exactly how YDKJ's FMOD audio thread
     * died the moment it was finally given a real queue to block on. */
    event_queue_native_init(q, slot);
    /* Publish last (#804): a reader that sees active also sees an initialised lock. */
    __atomic_store_n(&q->active, 1, __ATOMIC_RELEASE);

    evt_table_unlock();

    fprintf(stderr, "[evt] queue_create_direct -> id=%d key=0x%llX size=%d\n",
            slot + 1, (unsigned long long)key, size);
    return (uint32_t)(slot + 1);
}

int64_t sys_event_queue_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t attr_addr   = LV2_ARG_PTR(ctx, 1);
    uint64_t key         = LV2_ARG_U64(ctx, 2);
    int32_t  size        = LV2_ARG_S32(ctx, 3);

    if (size <= 0 || size > SYS_EVENT_QUEUE_BUF_MAX)
        size = SYS_EVENT_QUEUE_BUF_MAX;

    evt_table_lock();

    int slot = -1;
    for (int i = 0; i < SYS_EVENT_QUEUE_MAX; i++) {
        if (event_queue_slot_free(i)) { slot = i; break; }
    }
    if (slot < 0) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }

    sys_event_queue_info* q = &g_sys_event_queues[slot];
    memset(q, 0, sizeof(*q));
    q->key      = key;
    q->capacity = size;
    q->head     = 0;
    q->tail     = 0;
    q->count    = 0;
    q->type     = SYS_PPU_QUEUE;
    fprintf(stderr, "[evt] queue_create -> id=%d key=0x%llX size=%d\n",
            slot + 1, (unsigned long long)key, size);

    if (attr_addr != 0) {
        uint8_t* attr_raw = (uint8_t*)vm_to_host(attr_addr);
        uint32_t proto_be;
        memcpy(&proto_be, attr_raw, 4);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        proto_be = ((proto_be >> 24) & 0xFF) | ((proto_be >> 8) & 0xFF00) |
                   ((proto_be << 8) & 0xFF0000) | ((proto_be << 24) & 0xFF000000u);
#endif
        q->protocol = proto_be;

        uint32_t type_be;
        memcpy(&type_be, attr_raw + 4, 4);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        type_be = ((type_be >> 24) & 0xFF) | ((type_be >> 8) & 0xFF00) |
                  ((type_be << 8) & 0xFF0000) | ((type_be << 24) & 0xFF000000u);
#endif
        q->type = (int32_t)type_be;

        memcpy(q->name, attr_raw + 8, 8);
    }

    event_queue_native_init(q, slot);
    /* Publish last (#804): a reader that sees active also sees an initialised lock. */
    __atomic_store_n(&q->active, 1, __ATOMIC_RELEASE);

    uint32_t queue_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, queue_id);
    }

    evt_table_unlock();
    return CELL_OK;
}

int64_t sys_event_queue_destroy(ppu_context* ctx)
{
    uint32_t queue_id = LV2_ARG_U32(ctx, 0);
    /* r4 = mode: 0, or SYS_EVENT_QUEUE_DESTROY_FORCE. It was ignored. */
    int32_t  mode     = LV2_ARG_S32(ctx, 1);

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return getenv("YDKJ_EVT_LENIENT") ? CELL_OK : (int64_t)(int32_t)CELL_ESRCH;  /* idempotent teardown */
    if (mode != 0 && mode != SYS_EVENT_QUEUE_DESTROY_FORCE)
        return (int64_t)(int32_t)CELL_EINVAL;

    evt_table_lock();

    sys_event_queue_info* q = &g_sys_event_queues[queue_id - 1];
    if (!q->active) {
        evt_table_unlock();
        return getenv("YDKJ_EVT_LENIENT") ? CELL_OK : (int64_t)(int32_t)CELL_ESRCH;  /* idempotent teardown */
    }

    /* Receivers blocked in the queue. This used to delete the lock and
     * condition variable under them: a receiver parked with no timeout never
     * woke again. lv2: a plain destroy with waiters is EBUSY; FORCE wakes every
     * waiter with CELL_ECANCELED. The native lock and condition variable are
     * destroyed only after every pinned operation has left (see below), so a
     * call that passed admission just before this can still enter them safely
     * and will see !active. */
#ifdef _WIN32
    EnterCriticalSection(&q->lock);
    if (q->waiters > 0 && mode != SYS_EVENT_QUEUE_DESTROY_FORCE) {
        LeaveCriticalSection(&q->lock);
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_EBUSY;
    }
    q->active = 0;
    s_evt_queue_retiring[queue_id - 1] = 1;
    WakeAllConditionVariable(&q->not_empty);
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
    if (q->waiters > 0 && mode != SYS_EVENT_QUEUE_DESTROY_FORCE) {
        pthread_mutex_unlock(&q->lock);
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_EBUSY;
    }
    q->active = 0;
    s_evt_queue_retiring[queue_id - 1] = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
#endif

    /* Ports still wired to this queue are now unconnected: a send answers
     * ENOTCONN, and the stale index can no longer deliver into whatever queue
     * next reuses this slot. */
    for (int i = 0; i < SYS_EVENT_PORT_MAX; i++)
        if (g_sys_event_ports[i].active && g_sys_event_ports[i].connected_queue == (int32_t)queue_id)
            g_sys_event_ports[i].connected_queue = 0;

    evt_table_unlock();
    EVT_TEST_HOOK("event.destroy.inactive", queue_id);

    /* Every pinned operation, a woken receiver among them, leaves before the
     * native primitives go and the slot becomes reusable. The table lock is
     * not held across the wait: operations take it to unpin. */
    for (;;) {
        evt_table_lock();
        if (s_evt_queue_pins[queue_id - 1] == 0) {
            event_queue_native_destroy(q, (int)queue_id - 1);
            s_evt_queue_retiring[queue_id - 1] = 0;
            evt_table_unlock();
            return CELL_OK;
        }
        evt_table_unlock();
        EVT_TEST_HOOK("event.destroy.waiting_for_operations", queue_id);
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}

/* ---------------------------------------------------------------------------
 * sys_event_queue_receive
 *
 * r3 = queue_id
 * r4 = pointer to sys_event_t in guest memory
 * r5 = timeout_usec (0 = infinite)
 * -----------------------------------------------------------------------*/
/* A queue has a producer again (SPURS re-attach after a finalize). Without this
 * the cancel is permanent: the flag survives, every later receive fails, and a
 * title that tears its audio down and brings it back never runs again. */
static void event_queue_uncancel(uint32_t queue_id, uint64_t generation)
{
    sys_event_queue_info* q;
    if (!(generation ? event_queue_begin_generation(queue_id, generation, &q) :
                      event_queue_begin(queue_id, &q))) return;
#ifdef _WIN32
    EnterCriticalSection(&q->lock);
    const int changed = q->active && q->cancelled;
    if (changed) q->cancelled = 0;
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
    const int changed = q->active && q->cancelled;
    if (changed) q->cancelled = 0;
    pthread_mutex_unlock(&q->lock);
#endif
    event_queue_end(queue_id);
    if (changed)
        fprintf(stderr, "[evt] queue %u un-cancelled (producer attached again)\n", queue_id);
}

static void event_queue_cancel(uint32_t queue_id, uint64_t generation)
{
    sys_event_queue_info* q;
    if (!(generation ? event_queue_begin_generation(queue_id, generation, &q) :
                      event_queue_begin(queue_id, &q))) return;

#ifdef _WIN32
    EnterCriticalSection(&q->lock);
    const int changed = q->active;
    if (changed) {
        q->cancelled = 1;
        WakeAllConditionVariable(&q->not_empty);   /* every waiter, not one */
    }
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
    const int changed = q->active;
    if (changed) {
        q->cancelled = 1;
        pthread_cond_broadcast(&q->not_empty);
    }
    pthread_mutex_unlock(&q->lock);
#endif
    event_queue_end(queue_id);
    if (changed)
        fprintf(stderr, "[evt] queue %u cancelled (producer gone) -- waiters released\n",
                queue_id);
}

void sys_event_queue_uncancel_by_id(uint32_t id) { event_queue_uncancel(id, 0); }
void sys_event_queue_cancel_by_id(uint32_t id) { event_queue_cancel(id, 0); }
void sys_event_queue_uncancel_generation(uint32_t id, uint64_t generation)
{
    if (generation) event_queue_uncancel(id, generation);
}
void sys_event_queue_cancel_generation(uint32_t id, uint64_t generation)
{
    if (generation) event_queue_cancel(id, generation);
}

/* Diagnostic gates polled on every receive (~140k/s in GH3): read once. */
static int s_ps3_waitbt = -1, s_ydkj_sputask = -1, s_ydkj_spurs_ready = -1, s_ydkj_fakecomplete = -1, s_ydkj_hle_draw = -1;

/* The receive path proper, run with the queue pinned. */
static int64_t event_queue_receive_pinned(ppu_context* ctx, sys_event_queue_info* q,
                                          uint32_t queue_id, uint32_t event_addr,
                                          uint64_t timeout_us);

int64_t sys_event_queue_receive(ppu_context* ctx)
{
    uint32_t queue_id    = LV2_ARG_U32(ctx, 0);
    uint32_t event_addr  = LV2_ARG_PTR(ctx, 1);
    uint64_t timeout_us  = LV2_ARG_U64(ctx, 2);
    /* PPU_THREADGATE: the creating thread is now blocking -> workers may run
     * (PS3 priority semantics). Their job objects are fully initialized by now. */
    { extern void ydkj_release_pending_threads(void); ydkj_release_pending_threads(); }
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */
    if (ps3_log_verbose())
        fprintf(stderr, "[WAIT] event_queue_receive(q=%u timeout=%llu) tid=%llu cia=0x%08X lr=0x%08X\n",
                queue_id, (unsigned long long)timeout_us,
                (unsigned long long)ctx->thread_id, (uint32_t)ctx->cia, (uint32_t)ctx->lr);

    /* PS3_WAITBT: one-shot guest-stack dump per (tid,queue) so we can name the
     * exact game function the main thread is stuck polling in the flip loop. */
    if ((s_ps3_waitbt < 0 ? (s_ps3_waitbt = getenv("PS3_WAITBT") ? 1 : 0) : s_ps3_waitbt)) {
        static unsigned char seen[8][8] = {{0}};
        unsigned t = (unsigned)ctx->thread_id & 7, qk = queue_id & 7;
        if (!seen[t][qk]) {
            seen[t][qk] = 1;
            extern void ppu_dump_guest_stack(ppu_context*, const char*);
            char tag[48]; snprintf(tag, sizeof tag, "waitbt tid=%u q=%u", t, queue_id);
            ppu_dump_guest_stack(ctx, tag);
        }
    }

    /* A guest that receives on a queue id it never initialised gets ESRCH
     * straight back and, if it does not check, spins on it. That is the
     * guest's bug, but returning instantly makes it ours: GT5P's Job Manager
     * handler hit this and issued 2,323,673 receives in a 45-second boot,
     * pinning a core and starving the very threads that would have made
     * progress. Yield before answering -- it costs a mis-behaving caller
     * nothing it was entitled to, and stops one bad loop deciding how much
     * CPU every other thread gets. */
    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    /* WAITBT_EVERY=<n>: the same dump, but every nth wait per (tid,queue)
     * instead of once. The one-shot above names where a thread FIRST parks,
     * which is a boot-time answer; when a title runs for a while and then stops
     * doing something, the question is where it is parked at the END, and the
     * last dump in the log answers that. */
    { static int every = -1;
      if (every < 0) { const char* e = getenv("WAITBT_EVERY"); every = e ? atoi(e) : 0; }
      if (every > 0) {
          static unsigned n[8][8] = {{0}};
          unsigned t = (unsigned)ctx->thread_id & 7, qk = queue_id & 7;
          if ((n[t][qk]++ % (unsigned)every) == 0) {
              extern void ppu_dump_guest_stack(ppu_context*, const char*);
              char tag[64];
              snprintf(tag, sizeof tag, "wait#%u tid=%u q=%u",
                       n[t][qk] - 1u, t, queue_id);
              ppu_dump_guest_stack(ctx, tag);
          }
      } }

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    sys_event_queue_info* q;
    if (!event_queue_begin(queue_id, &q)) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    const int64_t rc = event_queue_receive_pinned(ctx, q, queue_id, event_addr, timeout_us);
    event_queue_end(queue_id);
    return rc;
}

static int64_t event_queue_receive_pinned(ppu_context* ctx, sys_event_queue_info* q,
                                          uint32_t queue_id, uint32_t event_addr,
                                          uint64_t timeout_us)
{
    /* SPURS bring-up: when a PPU thread is about to block forever for SPU
     * completion (libsre created the taskset correctly but never started its SPU
     * kernel), drive the title's REAL lifted SPU task runtime (image 22 @guest
     * 0x004F5F80) against the recorded SPURS context. It claims the ready task
     * from libsre's taskset and runs the task body -- real recompiled SPU code,
     * not a synthesized completion. Gated by YDKJ_SPUTASK; fire once. */
    if ((s_ydkj_sputask < 0 ? (s_ydkj_sputask = getenv("YDKJ_SPUTASK") ? 1 : 0) : s_ydkj_sputask) && timeout_us == 0 && g_ydkj_spurs_ctx_ea) {
        static int s_fired = 0;
        if (!s_fired) {
            s_fired = 1;
            extern uint8_t* vm_base;
            extern int spu_workload_dispatch_async(const uint8_t*, uint32_t, uint32_t);
            const uint8_t* elf = vm_base + 0x004F5F80u;
            size_t sz = spu_elf_image_size(elf, 2u * 1024 * 1024);
            fprintf(stderr, "[ydkj] block on q=%u -> dispatch real SPU task runtime "
                    "(img@0x4F5F80 sz=%zu ctx=0x%08X)\n", queue_id, sz, g_ydkj_spurs_ctx_ea);
            if (sz) spu_workload_dispatch_async(elf, (uint32_t)sz, g_ydkj_spurs_ctx_ea);
        }
    }

    /* YDKJ_SPURS_READY (diagnostic): break the SPURS bring-up deadlock from the
     * PPU side. cellSpursInitialize blocks forever (timeout=0) on the SPURS event
     * queues (q=1/q=4) awaiting the kernel/policy "ready" event, while the policy
     * (now running real code) waits for a workload the PPU only adds AFTER init
     * returns. Synthesize a ready event so init returns -> see whether the PPU
     * then reaches CreateTaskset and the running policy dispatches the cri task.
     * Returns a zero-ish SPU-thread-group event; refine the format if init rejects it. */
    if ((s_ydkj_spurs_ready < 0 ? (s_ydkj_spurs_ready = getenv("YDKJ_SPURS_READY") ? 1 : 0) : s_ydkj_spurs_ready) && (queue_id == 1 || queue_id == 4)
            && timeout_us == 0 && q->count == 0) {
        static int s_fire[8] = {0};
        if (s_fire[queue_id] < 64) {
            s_fire[queue_id]++;
            if (event_addr != 0) {
                uint64_t* out = (uint64_t*)vm_to_host(event_addr);
                /* Match the observed real port_send(port=4) shape: data1=0, data2=1,
                 * data3=0. source is the port name; use a SPURS-ish tag. Env
                 * YDKJ_RDY_D2 overrides data2 for quick format experiments. */
                const char* d2s = getenv("YDKJ_RDY_D2");
                uint64_t d2 = d2s ? (uint64_t)strtoull(d2s, 0, 0) : 1ULL;
                out[0] = bswap64(0x0000000000000000ULL); /* source/name */
                out[1] = 0; out[2] = bswap64(d2); out[3] = 0;
            }
            fprintf(stderr, "[ydkj] SPURS_READY: synthesized ready event on q=%u (#%d)\n",
                    queue_id, s_fire[queue_id]);
            return CELL_OK;
        }
    }

    /* YDKJ_FAKECOMPLETE (diagnostic): the SPURS task-completion events the SPU
     * would post to q=2/q=3 never arrive (SPU video task not running), so the
     * main thread times out after 30s and the title tears down. Synthesize a
     * completion so the wait returns -> see whether the game then advances to
     * asset load + menu draw (content). Returns immediately with a zero event. */
    if ((s_ydkj_fakecomplete < 0 ? (s_ydkj_fakecomplete = getenv("YDKJ_FAKECOMPLETE") ? 1 : 0) : s_ydkj_fakecomplete) && (queue_id == 2 || queue_id == 3) && q->count == 0) {
        if (event_addr != 0) {
            uint64_t* out = (uint64_t*)vm_to_host(event_addr);
            out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 0;
        }
        return CELL_OK;
    }
    /* YDKJ_HLE_DRAW (diagnostic): also unblock the AsyncLoad q=1 wait (timeout=0,
     * blocks forever) so the loader thread proceeds. Tests whether the game's
     * render/draw code is reachable once the completion waits are satisfied. */
    if ((s_ydkj_hle_draw < 0 ? (s_ydkj_hle_draw = getenv("YDKJ_HLE_DRAW") ? 1 : 0) : s_ydkj_hle_draw) && queue_id == 1 && timeout_us == 0 && q->count == 0) {
        static int s_n1 = 0;
        if (s_n1 < 256) { s_n1++;
            if (event_addr != 0) {
                uint64_t* out = (uint64_t*)vm_to_host(event_addr);
                out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 0;
            }
            return CELL_OK;
        }
    }
    /* Diagnostic: main-thread per-frame poll on q=2/q=3 (timeout ~30us) never
     * advances to content. Dump its guest call chain to identify the frame-loop
     * function + the value it waits on. Fires a few times. YDKJ_Q23STACK. */
    if ((queue_id == 2 || queue_id == 3) && getenv("YDKJ_Q23STACK")) {
#ifdef _WIN32
        static int _gs23 = 0; if (PS3_LOG_FIRST(_gs23, 4)) {
            void* fr[48]; unsigned short n=RtlCaptureStackBackTrace(0,48,fr,0);
            char* base=(char*)GetModuleHandleA(0);
            char ln[1000]; int p=snprintf(ln,sizeof ln,"[Q23STACK q=%u] host RVAs:",queue_id);
            for(unsigned short i=0;i<n && p<920;i++) p+=snprintf(ln+p,sizeof(ln)-p," %llX",(unsigned long long)((char*)fr[i]-base));
            fprintf(stderr,"%s\n",ln);
        }
#endif
    }

    /* Demand-driven sim-SPU dispatch. The game's persistent worker SPUs are
     * fed by event_port_send during ASSET LOAD, but its main loop never sends --
     * it just receives each worker's per-frame completion, expecting the SPU to
     * be free-running. A send-triggered dispatcher therefore starves the main
     * loop: the first frame consumes the completions left over from load and
     * every frame after blocks forever.
     *
     * Run the worker when the guest actually blocks on its completion queue
     * instead. That is exactly 1:1 by construction -- one run per event the
     * guest waits for -- so it can neither oversupply (which desynchronises the
     * queue and wedges the loop, the failure mode of forwarding every plain
     * WrOutMbox write) nor undersupply (the failure mode of one event per run,
     * when a worker signals more than once per frame).
     * ponytail: one attempt per receive, then fall through to the normal wait --
     * no retry loop, so a worker that genuinely produces nothing still blocks
     * rather than spinning. */
    if (q->count == 0 && timeout_us == 0) {
        extern int spu_dispatch_frame_by_queue(uint32_t, uint32_t);
        spu_dispatch_frame_by_queue(queue_id, 0);
    }

    EVT_TEST_HOOK("event.receive.before_lock", queue_id);
#ifdef _WIN32
    EnterCriticalSection(&q->lock);
    if (!q->active) {                   /* destroyed since the unlocked test */
        LeaveCriticalSection(&q->lock);
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    /* Counted while inside (every return below gives it back): destroy needs it
     * for its EBUSY / FORCE decision and to know when we are out. */
    q->waiters++;

    /* EVT_RECV_KICK=<qid>:<ms>: an infinite wait on that queue that sees
     * nothing for <ms> gets the last event pushed to the queue re-delivered.
     * For a completion queue whose producer intermittently loses a wakeup:
     * the waiter re-checks its own state and waits again if it was not done.
     * ponytail: papers over a lost SPU completion; find the loss to remove it. */
    static int s_kq = -1; static DWORD s_kms = 0;
    if (s_kq < 0) { const char* e = getenv("EVT_RECV_KICK"); s_kq = 0;
        if (e) { s_kq = atoi(e); const char* c = strchr(e, ':'); s_kms = c ? (DWORD)atoi(c + 1) : 500; } }
    if (timeout_us == 0 && s_kq == (int)queue_id && s_have_last_evt[queue_id - 1]) {
        while (q->count == 0 && q->active && !q->cancelled) {
            if (!SleepConditionVariableCS(&q->not_empty, &q->lock, s_kms) && q->count == 0) {
                sys_event_t evt = s_last_evt[queue_id - 1];
                q->waiters--;
                LeaveCriticalSection(&q->lock);
                { static int n = 0; if (n++ < 16)
                    fprintf(stderr, "[evt] EVT_RECV_KICK: q=%u idle %lu ms -> re-delivered last event\n",
                            queue_id, (unsigned long)s_kms); }
                ctx->gpr[4] = evt.source; ctx->gpr[5] = evt.data1;
                ctx->gpr[6] = evt.data2;  ctx->gpr[7] = evt.data3;
                if (event_addr) {
                    uint64_t* out = (uint64_t*)vm_to_host(event_addr);
                    out[0] = bswap64(evt.source); out[1] = bswap64(evt.data1);
                    out[2] = bswap64(evt.data2);  out[3] = bswap64(evt.data3);
                }
                return CELL_OK;
            }
        }
    }
    if (timeout_us == 0) {
        while (q->count == 0 && q->active && !q->cancelled) {
            SleepConditionVariableCS(&q->not_empty, &q->lock, INFINITE);
        }
        if (q->count == 0 && q->cancelled) {
            q->waiters--;
            LeaveCriticalSection(&q->lock);
            return (int64_t)(int32_t)CELL_ECANCELED;
        }
    } else if (timeout_us < 1000) {
        /* Sub-millisecond timeout = the title's non-blocking event poll (it polls
         * queues 2 & 3 every frame with a 30us timeout). Windows' ~15.6ms timer
         * granularity inflates even a 1ms SleepConditionVariableCS to ~15ms, so a
         * naive floor-to-1ms throttled the game's per-frame poll loop ~500x
         * (each frame ate ~30ms in two polls). Honor the intent: check once and
         * return ETIMEDOUT immediately if empty -- same result the game already
         * handles, just without the bogus 15ms stall. */
        if (q->count == 0 || !q->active) {
            q->waiters--;
            LeaveCriticalSection(&q->lock);
            return (int64_t)(int32_t)CELL_ETIMEDOUT;
        }
    } else {
        /* Wait to an absolute deadline. A fixed `timeout_us / 1000` per wait
         * truncated (1500 us became 1 ms) and restarted the FULL timeout after
         * every wake that found the queue empty (another receiver took the
         * event), so a contended timed receive could overrun without bound.
         * The slice is rounded up, so it never returns before the guest's
         * timeout, and an event that lands right at the deadline is still
         * taken (the loop re-tests the count before giving up). Past 2^40 us
         * (12.7 days) the QPC arithmetic would wrap; that is forever anyway. */
        const int64_t deadline = lv2_usec_deadline(timeout_us < (1ull << 40) ? timeout_us : (1ull << 40));
        while (q->count == 0 && q->active && !q->cancelled) {
            const DWORD ms = evt_ms_until(deadline);
            if (ms == 0) {
                q->waiters--;
                LeaveCriticalSection(&q->lock);
                return (int64_t)(int32_t)CELL_ETIMEDOUT;
            }
            SleepConditionVariableCS(&q->not_empty, &q->lock, ms);
        }
    }

    if (!q->active) {
        /* Destroyed with SYS_EVENT_QUEUE_DESTROY_FORCE while we waited: lv2
         * hands every waiter CELL_ECANCELED. */
        q->waiters--;
        LeaveCriticalSection(&q->lock);
        return (int64_t)(int32_t)CELL_ECANCELED;
    }
    if (q->count == 0 && q->cancelled) {
        q->waiters--;
        LeaveCriticalSection(&q->lock);
        return (int64_t)(int32_t)CELL_ECANCELED;
    }
    if (q->count == 0) {
        q->waiters--;
        LeaveCriticalSection(&q->lock);
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    sys_event_t evt = q->buffer[q->head];
    q->head = (q->head + 1) % q->capacity;
    q->count--;

    q->waiters--;
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
    if (!q->active) {                   /* destroyed since the unlocked test */
        pthread_mutex_unlock(&q->lock);
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    q->waiters++;                       /* see the _WIN32 branch */

    if (timeout_us == 0) {
        while (q->count == 0 && q->active && !q->cancelled) {
            pthread_cond_wait(&q->not_empty, &q->lock);
        }
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(timeout_us / 1000000);
        ts.tv_nsec += (long)((timeout_us % 1000000) * 1000);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        while (q->count == 0 && q->active && !q->cancelled) {
            int rc = pthread_cond_timedwait(&q->not_empty, &q->lock, &ts);
            if (rc == ETIMEDOUT && q->count == 0) {
                q->waiters--;
                pthread_mutex_unlock(&q->lock);
                return (int64_t)(int32_t)CELL_ETIMEDOUT;
            }
        }
    }

    if (!q->active) {                   /* FORCE-destroyed while waiting */
        q->waiters--;
        pthread_mutex_unlock(&q->lock);
        return (int64_t)(int32_t)CELL_ECANCELED;
    }
    if (q->count == 0 && q->cancelled) {
        q->waiters--;
        pthread_mutex_unlock(&q->lock);
        return (int64_t)(int32_t)CELL_ECANCELED;
    }
    if (q->count == 0) {
        q->waiters--;
        pthread_mutex_unlock(&q->lock);
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    sys_event_t evt = q->buffer[q->head];
    q->head = (q->head + 1) % q->capacity;
    q->count--;

    q->waiters--;
    pthread_mutex_unlock(&q->lock);
#endif

    /* lv2 sys_event_queue_receive returns the event in REGISTERS r4..r7
     * (r3=rc, r4=source, r5=data1, r6=data2, r7=data3) -- this is the ABI the
     * caller reads (e.g. the SPURS service func_00C5DAB0 checks r4==source key,
     * extracts the selector from r6). We were only writing the (legacy) memory
     * buffer, so callers that read the registers saw stale values -> the SPURS
     * dispatch failed its source check and re-received forever, never dispatching
     * handler B. Set the registers. */
    ctx->gpr[4] = evt.source;
    ctx->gpr[5] = evt.data1;
    ctx->gpr[6] = evt.data2;
    ctx->gpr[7] = evt.data3;
    { static int _r=0; if (getenv("PS3_EVT_RECV_TRACE") && PS3_LOG_FIRST(_r, 60)) fprintf(stderr,
        "[RECV] q=%u source=0x%llX data1=0x%llX data2=0x%llX\n", queue_id,
        (unsigned long long)evt.source, (unsigned long long)evt.data1,
        (unsigned long long)evt.data2); }

    /* Also write the (legacy) guest memory buffer in big-endian, for callers that
     * pass a real sys_event_t* and read from it. */
    if (event_addr != 0) {
        uint64_t* out = (uint64_t*)vm_to_host(event_addr);
        out[0] = bswap64(evt.source);
        out[1] = bswap64(evt.data1);
        out[2] = bswap64(evt.data2);
        out[3] = bswap64(evt.data3);
    }
    /* Diagnostic: prove the blocked receiver was WOKEN and is returning an event
     * (vs. staying blocked forever). Distinguishes a wake bug from game logic. */
    /* Was hardcoded to queue 1, which makes every other queue look silent: the
     * [WAIT] line prints on entry, so a queue with thousands of receives and no
     * deliveries is indistinguishable from one that is delivering fine.
     * PS3_EVT_RECV=<queue id> follows a different one; PS3_EVT_RECV=all follows
     * every queue. Default stays queue 1 so existing logs read the same. */
    {
        static int _sel = -2;
        if (_sel == -2) { const char* e = getenv("PS3_EVT_RECV");
                          _sel = !e ? 1 : (strcmp(e, "all") == 0 ? -1 : atoi(e)); }
    if (_sel == -1 || (int)queue_id == _sel) {
        static int _r = 0;
        if (PS3_LOG_FIRST(_r, 64))
            fprintf(stderr, "[evt] q=%u receive RETURNED to tid=%llu: src=0x%llX d1=0x%llX d2=0x%llX d3=0x%llX (qcount now %u)\n",
                    queue_id,
                    (unsigned long long)ctx->thread_id, (unsigned long long)evt.source,
                    (unsigned long long)evt.data1, (unsigned long long)evt.data2,
                    (unsigned long long)evt.data3, q->count);
    } }

    return CELL_OK;
}

int64_t sys_event_queue_tryreceive(ppu_context* ctx)
{
    uint32_t queue_id   = LV2_ARG_U32(ctx, 0);
    uint32_t event_addr = LV2_ARG_PTR(ctx, 1);
    int32_t  max_count  = LV2_ARG_S32(ctx, 2);
    uint32_t count_addr = LV2_ARG_PTR(ctx, 3);

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_event_queue_info* q;
    if (!event_queue_begin(queue_id, &q))
        return (int64_t)(int32_t)CELL_ESRCH;

    if (max_count <= 0) max_count = 1;

    int32_t received = 0;

#ifdef _WIN32
    EnterCriticalSection(&q->lock);
    if (!q->active) {
        LeaveCriticalSection(&q->lock);
        event_queue_end(queue_id);
        return (int64_t)(int32_t)CELL_ESRCH;
    }
#else
    pthread_mutex_lock(&q->lock);
    if (!q->active) {
        pthread_mutex_unlock(&q->lock);
        event_queue_end(queue_id);
        return (int64_t)(int32_t)CELL_ESRCH;
    }
#endif

    while (received < max_count && q->count > 0) {
        sys_event_t evt = q->buffer[q->head];
        q->head = (q->head + 1) % q->capacity;
        q->count--;

        if (event_addr != 0) {
            uint64_t* out = (uint64_t*)vm_to_host(event_addr + (uint32_t)(received * 32));
            out[0] = bswap64(evt.source);
            out[1] = bswap64(evt.data1);
            out[2] = bswap64(evt.data2);
            out[3] = bswap64(evt.data3);
        }
        received++;
    }

#ifdef _WIN32
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_unlock(&q->lock);
#endif

    if (count_addr != 0) {
        write_be32(count_addr, (uint32_t)received);
    }

    event_queue_end(queue_id);
    return CELL_OK;
}

int64_t sys_event_queue_drain(ppu_context* ctx)
{
    uint32_t queue_id = LV2_ARG_U32(ctx, 0);

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_event_queue_info* q;
    if (!event_queue_begin(queue_id, &q))
        return (int64_t)(int32_t)CELL_ESRCH;

#ifdef _WIN32
    EnterCriticalSection(&q->lock);
    if (!q->active) {
        LeaveCriticalSection(&q->lock);
        event_queue_end(queue_id);
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    q->head = 0;
    q->tail = 0;
    q->count = 0;
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
    if (!q->active) {
        pthread_mutex_unlock(&q->lock);
        event_queue_end(queue_id);
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    q->head = 0;
    q->tail = 0;
    q->count = 0;
    pthread_mutex_unlock(&q->lock);
#endif

    event_queue_end(queue_id);
    return CELL_OK;
}

/* =========================================================================
 * EVENT PORTS
 * ========================================================================= */

/* Helper to enqueue an event into a queue */
static int event_queue_push(sys_event_queue_info* q, const sys_event_t* evt)
{
    { const int qi = (int)(q - g_sys_event_queues);
      if (qi >= 0 && qi < SYS_EVENT_QUEUE_MAX) { s_last_evt[qi] = *evt; s_have_last_evt[qi] = 1; } }
    /* EVT_PUSHLOG=<qid>: log every push to that queue with the host caller, to
     * find which producer feeds a queue when nothing logs a port_send. */
    { static int s_q = -1; if (s_q < 0) { const char* e = getenv("EVT_PUSHLOG"); s_q = e ? atoi(e) : 0; }
      if (s_q && q == &g_sys_event_queues[s_q - 1]) { static int s_n = 0;
        if (s_n++ < 200) fprintf(stderr, "[evt-push] q=%d src=0x%llX d=0x%llX/0x%llX/0x%llX ra=%p\n",
                s_q, (unsigned long long)evt->source, (unsigned long long)evt->data1,
                (unsigned long long)evt->data2, (unsigned long long)evt->data3, __builtin_return_address(0)); } }
    /* PS3_EVQSTAT=<n>: every n pushes, report each live queue's push count and
     * how many events are sitting in it unread.
     *
     * For a deadlock the pending count is the whole answer. The R3000 spins
     * waiting for spu4; spu4 waits for SigNotify2 from the guest thread that
     * services an event queue; that thread sits in sys_event_queue_receive.
     * pending > 0 means the receiver is not waking (our bug); pending == 0
     * means nothing produced the event (the guest's, or a missing HLE
     * producer). Those need opposite fixes, and nothing else distinguishes
     * them. */
    { static int s_es = -1;
      if (s_es < 0) { const char* e = getenv("PS3_EVQSTAT");
                      s_es = e ? (atoi(e) > 0 ? atoi(e) : 2000) : 0; }
      if (s_es) { static unsigned long long np[SYS_EVENT_QUEUE_MAX + 1], n;
          const unsigned qi = (unsigned)(q - g_sys_event_queues) + 1u;
          if (qi <= SYS_EVENT_QUEUE_MAX) np[qi]++;
          if ((++n % (unsigned long long)s_es) == 0) {
              fprintf(stderr, "[evqstat] %llu pushes;", n);
              for (unsigned k = 1; k <= SYS_EVENT_QUEUE_MAX; k++)
                  if (np[k] || g_sys_event_queues[k - 1].count)
                      fprintf(stderr, " q%u[pushed=%llu pending=%u]", k, np[k],
                              (unsigned)g_sys_event_queues[k - 1].count);
              fprintf(stderr, "\n"); fflush(stderr);
          } } }
#ifdef _WIN32
    EnterCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
#endif
    if (!q->active) {                   /* destroyed while this call held its pin */
#ifdef _WIN32
        LeaveCriticalSection(&q->lock);
#else
        pthread_mutex_unlock(&q->lock);
#endif
        return -1;
    }

    if (q->count >= q->capacity) {
#ifdef _WIN32
        LeaveCriticalSection(&q->lock);
#else
        pthread_mutex_unlock(&q->lock);
#endif
        return -1; /* full */
    }

    q->buffer[q->tail] = *evt;
    q->tail = (q->tail + 1) % q->capacity;
    q->count++;

#ifdef _WIN32
    WakeConditionVariable(&q->not_empty);
    LeaveCriticalSection(&q->lock);
#else
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
#endif

    return 0;
}

/* EXPERIMENT: inject an event into a queue by id, to probe whether unblocking
 * the SPURS completion queue (q=1) lets the PPU reach its render loop. */
int sys_event_queue_inject(uint32_t qid, uint64_t source,
                           uint64_t d1, uint64_t d2, uint64_t d3)
{
    sys_event_queue_info* q;
    if (!event_queue_begin(qid, &q)) return -1;
    sys_event_t evt; evt.source = source; evt.data1 = d1; evt.data2 = d2; evt.data3 = d3;
    const int rc = event_queue_push(q, &evt);
    event_queue_end(qid);
    return rc;
}

int64_t sys_event_port_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);
    int32_t  port_type   = LV2_ARG_S32(ctx, 1);
    uint64_t name        = LV2_ARG_U64(ctx, 2);

    evt_table_lock();

    int slot = -1;
    for (int i = 0; i < SYS_EVENT_PORT_MAX; i++) {
        if (!g_sys_event_ports[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }

    sys_event_port_info* p = &g_sys_event_ports[slot];
    memset(p, 0, sizeof(*p));
    p->active = 1;
    p->type   = port_type;
    p->name   = name;
    p->connected_queue = 0;

    uint32_t port_id = (uint32_t)(slot + 1);
    fprintf(stderr, "[evt] port_create -> id=%u type=%d name=0x%llX\n",
            port_id, (int)port_type, (unsigned long long)name);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, port_id);
    }

    evt_table_unlock();
    return CELL_OK;
}

int64_t sys_event_port_destroy(ppu_context* ctx)
{
    uint32_t port_id = LV2_ARG_U32(ctx, 0);

    if (port_id == 0 || port_id > SYS_EVENT_PORT_MAX)
        return getenv("YDKJ_EVT_LENIENT") ? CELL_OK : (int64_t)(int32_t)CELL_ESRCH;  /* idempotent teardown */

    evt_table_lock();

    sys_event_port_info* p = &g_sys_event_ports[port_id - 1];
    if (!p->active) {
        evt_table_unlock();
        return getenv("YDKJ_EVT_LENIENT") ? CELL_OK : (int64_t)(int32_t)CELL_ESRCH;  /* idempotent teardown */
    }

    p->active = 0;
    evt_table_unlock();
    return CELL_OK;
}

int64_t sys_event_port_connect_local(ppu_context* ctx)
{
    uint32_t port_id  = LV2_ARG_U32(ctx, 0);
    uint32_t queue_id = LV2_ARG_U32(ctx, 1);

    if (port_id == 0 || port_id > SYS_EVENT_PORT_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;
    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;
    fprintf(stderr, "[evt] port_connect(port=%u -> queue=%u)\n", port_id, queue_id);

    evt_table_lock();

    sys_event_port_info* p = &g_sys_event_ports[port_id - 1];
    if (!p->active) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    if (!g_sys_event_queues[queue_id - 1].active) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    if (p->connected_queue != 0) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_EISCONN;
    }

    p->connected_queue = (int32_t)queue_id;
    evt_table_unlock();
    /* Port->queue wiring was invisible: create and connect logged nothing, so a
     * queue nobody is wired to reads exactly like one that is. GT5P's PDI queue
     * takes 1,901 receives and delivers zero events; knowing whether any port
     * points at it is the difference between "no sender ran" and "no sender
     * exists". */
    fprintf(stderr, "[evt] port_connect_local(port=%u -> q=%u)\n", port_id, queue_id);
    return CELL_OK;
}

int64_t sys_event_port_disconnect(ppu_context* ctx)
{
    uint32_t port_id = LV2_ARG_U32(ctx, 0);

    if (port_id == 0 || port_id > SYS_EVENT_PORT_MAX)
        return getenv("YDKJ_EVT_LENIENT") ? CELL_OK : (int64_t)(int32_t)CELL_ESRCH;  /* idempotent teardown */

    evt_table_lock();

    sys_event_port_info* p = &g_sys_event_ports[port_id - 1];
    if (!p->active) {
        evt_table_unlock();
        /* YDKJ: libsre (cellSpursInitialize) disconnects a port it already
         * destroyed (our small reused port-ids make its second teardown hit an
         * inactive slot) -> lv2 ESRCH -> "SPURS is aborted" assertion in
         * event_helper.c. Idempotent teardown (return OK when already gone)
         * removes the spurious abort without fabricating anything game-visible. */
        return getenv("YDKJ_EVT_LENIENT") ? CELL_OK : (int64_t)(int32_t)CELL_ESRCH;
    }

    if (p->connected_queue == 0) {
        evt_table_unlock();
        return getenv("YDKJ_EVT_LENIENT") ? CELL_OK : (int64_t)(int32_t)CELL_ENOTCONN;
    }

    p->connected_queue = 0;
    evt_table_unlock();
    return CELL_OK;
}

/* Public helper for non-syscall callers: push an event into a queue by
 * ID. Returns 0 on success, -1 if the queue is unknown/inactive or full. */
int sys_event_queue_push_by_id(uint32_t queue_id,
                               uint64_t source, uint64_t data1,
                               uint64_t data2,  uint64_t data3)
{
    sys_event_queue_info* q;
    if (!event_queue_begin(queue_id, &q)) return -1;
    sys_event_t evt;
    evt.source = source;
    evt.data1  = data1;
    evt.data2  = data2;
    evt.data3  = data3;
    const int rc = event_queue_push(q, &evt);
    event_queue_end(queue_id);
    return rc;
}

/* Return a guest status, distinguishing a dead binding from a full queue.
 * Validation and pinning are atomic with respect to destroy/recreate. */
uint32_t sys_event_queue_push_generation(uint32_t id, uint64_t generation,
                                          uint64_t source, uint64_t data1,
                                          uint64_t data2, uint64_t data3)
{
    sys_event_queue_info* q;
    if (!event_queue_begin_generation(id, generation, &q)) return CELL_ENOTCONN;
    const sys_event_t evt = {source, data1, data2, data3};
    const int rc = event_queue_push(q, &evt);
    const uint32_t result = rc == 0 ? CELL_OK :
        (event_queue_is_active(id) ? CELL_EBUSY : CELL_ENOTCONN);
    event_queue_end(id);
    return result;
}

/* Periodic timer send. The queue is pinned before the timer's expiration
 * advances: a send that starts after destroy leaves the expiration alone,
 * one admitted before it runs to completion ahead of the destroy. Returns 0
 * when the queue is gone. A full queue drops the event, as before. */
int sys_event_queue_push_periodic_by_id(uint32_t queue_id, uint64_t source,
                                        uint64_t data1, uint64_t data2,
                                        uint64_t* next_expire, uint64_t period_usec)
{
    sys_event_queue_info* q;
    if (!event_queue_begin(queue_id, &q)) return 0;
    sys_event_t evt;
    evt.source = source;
    evt.data1  = data1;
    evt.data2  = data2;
    evt.data3  = *next_expire;
    *next_expire += period_usec;
    (void)event_queue_push(q, &evt);
    event_queue_end(queue_id);
    return 1;
}

/* Public helper: resolve an event queue by its ipc_key (as registered at
 * sys_event_queue_create). Returns the queue_id (1-based) or 0 if none. Used by
 * cellAudio to route the audio-period notify event to the game's queue. */
uint32_t sys_event_find_queue_by_key(uint64_t key)
{
    if (key == 0) return 0;
    for (int i = 0; i < SYS_EVENT_QUEUE_MAX; i++) {
        if (g_sys_event_queues[i].active && g_sys_event_queues[i].key == key)
            return (uint32_t)(i + 1);
    }
    return 0;
}

int64_t sys_event_port_send(ppu_context* ctx)
{
    uint32_t port_id = LV2_ARG_U32(ctx, 0);
    uint64_t data1   = LV2_ARG_U64(ctx, 1);
    uint64_t data2   = LV2_ARG_U64(ctx, 2);
    uint64_t data3   = LV2_ARG_U64(ctx, 3);
    static int s_send_stack = -1; if (s_send_stack < 0) s_send_stack = getenv("PS3_EVT_SEND_STACK") != NULL;
    if (s_send_stack) { static unsigned char seen[8]={0}; unsigned pk=port_id&7;
        if(!seen[pk]){ seen[pk]=1; extern void ppu_dump_guest_stack(ppu_context*,const char*);
            char tag[40]; snprintf(tag,sizeof tag,"port_send producer port=%u",port_id); ppu_dump_guest_stack(ctx,tag); } }
    if (ps3_log_verbose()) fprintf(stderr, "[evt] port_send(port=%u data=0x%llX/0x%llX/0x%llX)\n",
            port_id, (unsigned long long)data1, (unsigned long long)data2, (unsigned long long)data3);

    if (port_id == 0 || port_id > SYS_EVENT_PORT_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    evt_table_lock();
    sys_event_port_info* p = &g_sys_event_ports[port_id - 1];
    if (!p->active) {
        /* YDKJ: cellSpurs (libsre) sends its REAL completion via port_send(port=N)
         * but creates the port through a path whose id doesn't map to our port slot,
         * so the port is never "active" here and the real SPURS ready/completion event
         * (e.g. port=4 data=0/1/0) is dropped -> cellSpursInitialize deadlocks on q=N.
         * Bridge: if an event QUEUE with the same id is active, deliver the REAL event
         * to it (not a synthesized payload). This is the genuine completion the title
         * sends; we only fix the port->queue routing our HLE lost. Env YDKJ_PORTROUTE
         * (default ON) can be disabled for A/B. */
        if (port_id <= SYS_EVENT_QUEUE_MAX && g_sys_event_queues[port_id - 1].active
                && (!getenv("YDKJ_NO_PORTROUTE"))) {
            (void)event_queue_pin_locked(port_id);   /* active was just read under the table lock */
            evt_table_unlock();
            sys_event_queue_info* rq = &g_sys_event_queues[port_id - 1];
            sys_event_t revt; revt.source = 0; revt.data1 = data1; revt.data2 = data2; revt.data3 = data3;
            int rc = event_queue_push(rq, &revt);
            event_queue_end(port_id);
            fprintf(stderr, "[evt] port_send(port=%u): port inactive -> ROUTED real event to queue id=%u (data=0x%llX/0x%llX/0x%llX) rc=%d\n",
                    port_id, port_id, (unsigned long long)data1, (unsigned long long)data2, (unsigned long long)data3, rc);
            return (rc < 0) ? (int64_t)(int32_t)CELL_EBUSY : CELL_OK;
        }
        evt_table_unlock();
        fprintf(stderr, "[evt] port_send(port=%u): port NOT ACTIVE\n", port_id);
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    if (p->connected_queue == 0) {
        evt_table_unlock();
        fprintf(stderr, "[evt] port_send(port=%u): NOT CONNECTED to any queue\n", port_id);
        return (int64_t)(int32_t)CELL_ENOTCONN;
    }
    const int32_t qidx = p->connected_queue;
    const uint64_t port_name = p->name;
    if (!event_queue_pin_locked((uint32_t)qidx)) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    evt_table_unlock();
    if (ps3_log_verbose()) fprintf(stderr, "[evt] port_send(port=%u) -> queue id=%d (source=0x%llX)\n",
            port_id, qidx, (unsigned long long)port_name);

    sys_event_queue_info* q = &g_sys_event_queues[qidx - 1];

    sys_event_t evt;
    evt.source = port_name;
    evt.data1  = data1;
    evt.data2  = data2;
    evt.data3  = data3;

    /* Per-frame sim-SPU trigger: the game sends the work-descriptor EA (data2) to
     * a "start" queue and waits on the SPU's completion queue (start+1). Re-run
     * that SPU with the work EA so it produces this frame's result + completion.
     *
     * Dispatch BEFORE the push, and skip the push entirely when a sim SPU took
     * the work: on hardware the SPU thread is what drains its start queue, and we
     * have no such thread -- so pushing anyway leaves the event queued forever.
     * The queue then fills after ~190 frames and event_queue_push returns EBUSY,
     * which the guest asserts on (SpuThreadGroup.cpp:315 ret == CELL_OK). */
    { extern int spu_dispatch_frame_by_queue(uint32_t, uint32_t);
      /* Stage the full event for the SPU's sys_spu_thread_receive_event
       * (stop 0x110): the worker reads back {CELL_OK, data1, data2, data3} and
       * takes its work-descriptor EA from those, so data2 alone is not enough. */
      extern uint32_t g_spu_pending_evt[3];
      extern int      g_spu_pending_evt_valid;
      g_spu_pending_evt[0] = (uint32_t)data1;
      g_spu_pending_evt[1] = (uint32_t)data2;
      g_spu_pending_evt[2] = (uint32_t)data3;
      g_spu_pending_evt_valid = 1;
      if (spu_dispatch_frame_by_queue((uint32_t)qidx + 1, (uint32_t)data2)) {
          event_queue_end((uint32_t)qidx);
          return CELL_OK;
      }
      g_spu_pending_evt_valid = 0; }

    if (event_queue_push(q, &evt) < 0) {
        const int active = event_queue_is_active((uint32_t)qidx);
        event_queue_end((uint32_t)qidx);
        if (!active)
            return (int64_t)(int32_t)CELL_ESRCH;
        fprintf(stderr, "[evt] port_send(port=%u): queue %d FULL -> EBUSY%c",
                port_id, qidx, 10);
        return (int64_t)(int32_t)CELL_EBUSY;
    }

    event_queue_end((uint32_t)qidx);
    return CELL_OK;
}

/* =========================================================================
 * EVENT FLAGS
 * ========================================================================= */

int64_t sys_event_flag_create(ppu_context* ctx);

/* An event flag the runtime makes for a guest object (no attribute block),
 * its id stored big-endian at the guest address id_out. */
int64_t sys_event_flag_create_host(uint32_t id_out, uint64_t init_pattern)
{
    ppu_context c;
    memset(&c, 0, sizeof c);
    c.gpr[3] = id_out;
    c.gpr[4] = 0;
    c.gpr[5] = init_pattern;
    return sys_event_flag_create(&c);
}

int64_t sys_event_flag_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t attr_addr   = LV2_ARG_PTR(ctx, 1);
    uint64_t init_pattern = LV2_ARG_U64(ctx, 2);

    evt_table_lock();

    int slot = -1;
    for (int i = 0; i < SYS_EVENT_FLAG_MAX; i++) {
        if (!g_sys_event_flags[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }

    sys_event_flag_info* f = &g_sys_event_flags[slot];
    memset(f, 0, sizeof(*f));
    f->active  = 1;
    f->pattern = init_pattern;

    if (attr_addr != 0) {
        uint8_t* attr_raw = (uint8_t*)vm_to_host(attr_addr);
        uint32_t proto_be, type_be;
        memcpy(&proto_be, attr_raw, 4);
        memcpy(&type_be, attr_raw + 4, 4);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        proto_be = ((proto_be >> 24) & 0xFF) | ((proto_be >> 8) & 0xFF00) |
                   ((proto_be << 8) & 0xFF0000) | ((proto_be << 24) & 0xFF000000u);
        type_be  = ((type_be >> 24) & 0xFF)  | ((type_be >> 8) & 0xFF00) |
                   ((type_be << 8) & 0xFF0000) | ((type_be << 24) & 0xFF000000u);
#endif
        f->protocol = proto_be;
        f->type     = type_be;
        memcpy(f->name, attr_raw + 8, 8);
    }

#ifdef _WIN32
    InitializeCriticalSection(&f->lock);
    InitializeConditionVariable(&f->cv);
#else
    pthread_mutex_init(&f->lock, NULL);
    pthread_cond_init(&f->cv, NULL);
#endif

    uint32_t flag_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, flag_id);
    }
    { char nm[9]; memcpy(nm, f->name, 8); nm[8]=0;
      for(int i=0;i<8;i++) if(nm[i] && (nm[i]<32||nm[i]>126)) nm[i]='.';
      fprintf(stderr, "[evt] flag_create id=%u name=\"%s\" init=0x%llX type=%u\n",
              flag_id, nm, (unsigned long long)init_pattern, f->type); }

    evt_table_unlock();
    return CELL_OK;
}

int64_t sys_event_flag_destroy(ppu_context* ctx)
{
    uint32_t flag_id = LV2_ARG_U32(ctx, 0);

    if (flag_id == 0 || flag_id > SYS_EVENT_FLAG_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    evt_table_lock();

    sys_event_flag_info* f = &g_sys_event_flags[flag_id - 1];
    if (!f->active) {
        evt_table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }

#ifdef _WIN32
    DeleteCriticalSection(&f->lock);
#else
    pthread_cond_destroy(&f->cv);
    pthread_mutex_destroy(&f->lock);
#endif

    f->active = 0;
    evt_table_unlock();
    return CELL_OK;
}

int64_t sys_event_flag_destroy_host(uint32_t id)
{
    ppu_context ctx;
    memset(&ctx, 0, sizeof(ctx)); ctx.gpr[3] = id;
    return sys_event_flag_destroy(&ctx);
}

int64_t sys_event_flag_set_host(uint32_t id, uint64_t bits)
{
    ppu_context ctx;
    memset(&ctx, 0, sizeof(ctx)); ctx.gpr[3] = id; ctx.gpr[4] = bits;
    return sys_event_flag_set(&ctx);
}
int64_t sys_event_flag_clear_host(uint32_t id, uint64_t mask)
{
    ppu_context ctx;
    memset(&ctx, 0, sizeof(ctx)); ctx.gpr[3] = id; ctx.gpr[4] = mask;
    return sys_event_flag_clear(&ctx);
}

/* Check if wait condition is met */
static int flag_check(uint64_t pattern, uint64_t bitpat, uint32_t mode)
{
    if (mode & SYS_EVENT_FLAG_WAIT_AND) {
        return (pattern & bitpat) == bitpat;
    } else {
        /* OR mode */
        return (pattern & bitpat) != 0;
    }
}

/* ---------------------------------------------------------------------------
 * sys_event_flag_wait
 *
 * r3 = flag_id
 * r4 = bitpattern (u64)
 * r5 = mode (AND/OR + clear flags)
 * r6 = pointer to receive result pattern (u64*)
 * r7 = timeout_usec (0 = infinite)
 * -----------------------------------------------------------------------*/
int64_t sys_event_flag_wait(ppu_context* ctx)
{
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */
    uint32_t flag_id    = LV2_ARG_U32(ctx, 0);
    uint64_t bitpat     = LV2_ARG_U64(ctx, 1);
    uint32_t mode       = LV2_ARG_U32(ctx, 2);
    uint32_t result_addr = LV2_ARG_PTR(ctx, 3);
    { static int n=0; if(PS3_LOG_FIRST(n, 30)) fprintf(stderr,"[WAIT] event_flag_wait(flag=%u pat=0x%llX mode=%u)\n", flag_id,(unsigned long long)bitpat,mode); }
    uint64_t timeout_us = LV2_ARG_U64(ctx, 4);
    { static int _w=0; if (PS3_LOG_FIRST(_w, 40)) fprintf(stderr, "[WAIT] event_flag_wait(flag=%u bits=0x%llX timeout=%llu)\n", flag_id, (unsigned long long)bitpat, (unsigned long long)timeout_us); }
    /* SPU-completion shim (targeted): the main thread spins in func_003319D0 until
     * *(r29+0x24) (a completion counter the SPU would increment) reaches the target
     * *(r29). Since we don't yet run the SPU workload, satisfy that counter so the
     * main thread proceeds into its REAL recompiled render code. r29 is live in ctx
     * (the loop calls lv2_syscall(ctx) with r3=flag=1000). Endian-agnostic raw copy. */
    if (bitpat == 0) {
        /* bits==0 is the degenerate completion-poll (func_003319D0): the loop
         * spins until *(r29+0x24) == *(r29) -- a counter the SPU would advance.
         * Satisfy it so the main thread proceeds into real recompiled code. */
        uint32_t obj = (uint32_t)ctx->gpr[29];
        uint8_t* tgt = (uint8_t*)vm_to_host(obj);
        uint8_t* cur = (uint8_t*)vm_to_host(obj + 0x24);
        static int _n=0; if (PS3_LOG_FIRST(_n, 12))
            fprintf(stderr, "[evt] SPU-completion shim: flag=%u r29=0x%08X target=%02X%02X%02X%02X cur=%02X%02X%02X%02X -> satisfied\n",
                    flag_id, obj, tgt[0],tgt[1],tgt[2],tgt[3], cur[0],cur[1],cur[2],cur[3]);
        cur[0]=tgt[0]; cur[1]=tgt[1]; cur[2]=tgt[2]; cur[3]=tgt[3];
        return CELL_OK;
    }

    if (flag_id == 0 || flag_id > SYS_EVENT_FLAG_MAX) {
        { static int _e=0; if(PS3_LOG_FIRST(_e, 8)) fprintf(stderr,"[evt] flag_wait flag=%u OUT-OF-RANGE (max=%d) -> ESRCH\n", flag_id, SYS_EVENT_FLAG_MAX); }
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    /* PS3_EVF_OK_IF_MISSING (diagnostic, env-gated): the game busy-spins ~145k times on
     * event_flag_wait(flag=100 bits=0x2) with a GARBAGE mode (0x38CAE4) on a
     * NEVER-CREATED flag -> ESRCH each time. Test whether returning CELL_OK
     * (as if the flag were set) breaks the spin and lets the game progress into
     * real render code. Diagnostic only; identifies whether the spin is the gate. */
    { static int s_f = -1; if (s_f < 0) s_f = getenv("PS3_EVF_OK_IF_MISSING") ? 1 : 0;
      if (s_f && !g_sys_event_flags[flag_id-1].active) {
        static int _n=0; if(PS3_LOG_FIRST(_n, 4)) fprintf(stderr,"[evt] PS3_EVF_OK_IF_MISSING: flag=%u -> return CELL_OK (break spin)\n", flag_id);
        if (result_addr != 0) { write_be32(result_addr, (uint32_t)(bitpat>>32)); write_be32(result_addr+4, (uint32_t)bitpat); }
        return CELL_OK;
      } }
    sys_event_flag_info* f = &g_sys_event_flags[flag_id - 1];
    if (!f->active) {
        { static int _e=0; if(PS3_LOG_FIRST(_e, 8)) {
            uint32_t r29=(uint32_t)ctx->gpr[29], r30=(uint32_t)ctx->gpr[30], r31=(uint32_t)ctx->gpr[31], r3g=(uint32_t)ctx->gpr[3];
            fprintf(stderr,"[evt] flag_wait flag=%u NOT ACTIVE -> ESRCH; r3=0x%08X r29=0x%08X r30=0x%08X r31=0x%08X\n", flag_id, r3g, r29, r30, r31);
            /* dump the loop's likely counter object (r29-relative, like the flag=1000 shim's *(r29)/*(r29+0x24)) */
            if (r29 && r29 < 0x10000000u) { uint8_t* p=(uint8_t*)vm_to_host(r29);
              fprintf(stderr,"     [r29+0x00..0x30]:"); for(int i=0;i<0x34;i+=4) fprintf(stderr," %02X%02X%02X%02X",p[i],p[i+1],p[i+2],p[i+3]); fprintf(stderr,"\n"); }
        } }
        /* Titles busy-wait on a not-yet-created (or, via the 141/142 syscall
         * collision, a usleep-that-lands-here) flag, hot-spinning at 100% and
         * starving the RSX FIFO-drain / producer thread that would satisfy the
         * condition -- making progress timing-dependent (e.g. rubberducky's
         * cellGcmFinish ref-sync). Yield so the busy-wait is cooperative and the
         * other thread gets to run; still returns ESRCH. ponytail: a scheduling
         * yield, not a semantic change; the real fix is the syscall-number table. */
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    { static int _a=0; if(PS3_LOG_FIRST(_a, 8)) fprintf(stderr,"[evt] flag_wait flag=%u ACTIVE, pattern=0x%llX awaiting bits=0x%llX -> BLOCK\n", flag_id,(unsigned long long)f->pattern,(unsigned long long)bitpat); }

    if (bitpat == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    /* PS3_EVF_FORCE (diagnostic): the game's init blocks polling event_flag
     * (flag=100 bits=0x2) for a subsystem/SPU completion that our HLE never fires,
     * so boot stalls on a black screen. Force-satisfy the wait (set the awaited
     * bits) to see if the game advances into its real render/content code. Blunt;
     * identifies the gate. */
    { static int s_fe = -1; if (s_fe < 0) s_fe = getenv("PS3_EVF_FORCE") ? 1 : 0;
      if (s_fe && f->active && !flag_check(f->pattern, bitpat, mode)) {
        static int _n = 0; if (PS3_LOG_FIRST(_n, 20))
            fprintf(stderr, "[evt] PS3_EVF_FORCE: force-satisfy flag=%u bits=0x%llX mode=%u\n",
                    flag_id, (unsigned long long)bitpat, mode);
#ifdef _WIN32
        EnterCriticalSection(&f->lock); f->pattern |= bitpat; LeaveCriticalSection(&f->lock);
#else
        pthread_mutex_lock(&f->lock); f->pattern |= bitpat; pthread_mutex_unlock(&f->lock);
#endif
      } }

#ifdef _WIN32
    EnterCriticalSection(&f->lock);

    if (timeout_us == 0) {
        while (!flag_check(f->pattern, bitpat, mode) && f->active) {
            SleepConditionVariableCS(&f->cv, &f->lock, INFINITE);
        }
    } else if (timeout_us < 1000) {
        /* Sub-ms timed wait: poll the pattern to a QPC deadline instead of a
         * floored-to-1ms condvar wait. Safe to poll: f->pattern only changes
         * under f->lock (sys_event_flag_set/clear), so yielding with the lock
         * dropped never misses a committed pattern change -- it just re-reads
         * the latest value on the next lock acquisition. */
        int64_t deadline = lv2_usec_deadline(timeout_us);
        while (!flag_check(f->pattern, bitpat, mode) && f->active) {
            if (lv2_deadline_passed(deadline)) {
                /* Write current pattern even on timeout */
                if (result_addr != 0) {
                    uint64_t* out = (uint64_t*)vm_to_host(result_addr);
                    *out = bswap64(f->pattern);
                }
                LeaveCriticalSection(&f->lock);
                return (int64_t)(int32_t)CELL_ETIMEDOUT;
            }
            LeaveCriticalSection(&f->lock);
            SwitchToThread();
            EnterCriticalSection(&f->lock);
        }
    } else {
        DWORD ms = (DWORD)(timeout_us / 1000);
        while (!flag_check(f->pattern, bitpat, mode) && f->active) {
            if (!SleepConditionVariableCS(&f->cv, &f->lock, ms)) {
                if (GetLastError() == ERROR_TIMEOUT) {
                    /* Write current pattern even on timeout */
                    if (result_addr != 0) {
                        uint64_t* out = (uint64_t*)vm_to_host(result_addr);
                        *out = bswap64(f->pattern);
                    }
                    LeaveCriticalSection(&f->lock);
                    return (int64_t)(int32_t)CELL_ETIMEDOUT;
                }
            }
        }
    }

    uint64_t result = f->pattern;

    /* Clear matched bits if requested */
    if (mode & SYS_EVENT_FLAG_WAIT_CLEAR) {
        f->pattern &= ~bitpat;
    } else if (mode & SYS_EVENT_FLAG_WAIT_CLEAR_ALL) {
        f->pattern = 0;
    }

    if (result_addr != 0) {
        uint64_t* out = (uint64_t*)vm_to_host(result_addr);
        *out = bswap64(result);
    }

    LeaveCriticalSection(&f->lock);
#else
    pthread_mutex_lock(&f->lock);

    if (timeout_us == 0) {
        while (!flag_check(f->pattern, bitpat, mode) && f->active) {
            pthread_cond_wait(&f->cv, &f->lock);
        }
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(timeout_us / 1000000);
        ts.tv_nsec += (long)((timeout_us % 1000000) * 1000);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        while (!flag_check(f->pattern, bitpat, mode) && f->active) {
            int rc = pthread_cond_timedwait(&f->cv, &f->lock, &ts);
            if (rc == ETIMEDOUT) {
                if (result_addr != 0) {
                    uint64_t* out = (uint64_t*)vm_to_host(result_addr);
                    *out = bswap64(f->pattern);
                }
                pthread_mutex_unlock(&f->lock);
                return (int64_t)(int32_t)CELL_ETIMEDOUT;
            }
        }
    }

    uint64_t result = f->pattern;

    if (mode & SYS_EVENT_FLAG_WAIT_CLEAR) {
        f->pattern &= ~bitpat;
    } else if (mode & SYS_EVENT_FLAG_WAIT_CLEAR_ALL) {
        f->pattern = 0;
    }

    if (result_addr != 0) {
        uint64_t* out = (uint64_t*)vm_to_host(result_addr);
        *out = bswap64(result);
    }

    pthread_mutex_unlock(&f->lock);
#endif

    return CELL_OK;
}

int64_t sys_event_flag_trywait(ppu_context* ctx)
{
    uint32_t flag_id     = LV2_ARG_U32(ctx, 0);
    uint64_t bitpat      = LV2_ARG_U64(ctx, 1);
    uint32_t mode        = LV2_ARG_U32(ctx, 2);
    uint32_t result_addr = LV2_ARG_PTR(ctx, 3);

    if (flag_id == 0 || flag_id > SYS_EVENT_FLAG_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_event_flag_info* f = &g_sys_event_flags[flag_id - 1];
    if (!f->active)
        return (int64_t)(int32_t)CELL_ESRCH;

#ifdef _WIN32
    EnterCriticalSection(&f->lock);
#else
    pthread_mutex_lock(&f->lock);
#endif

    if (!flag_check(f->pattern, bitpat, mode)) {
        if (result_addr != 0) {
            uint64_t* out = (uint64_t*)vm_to_host(result_addr);
            *out = bswap64(f->pattern);
        }
#ifdef _WIN32
        LeaveCriticalSection(&f->lock);
#else
        pthread_mutex_unlock(&f->lock);
#endif
        return (int64_t)(int32_t)CELL_EBUSY;
    }

    uint64_t result = f->pattern;

    if (mode & SYS_EVENT_FLAG_WAIT_CLEAR) {
        f->pattern &= ~bitpat;
    } else if (mode & SYS_EVENT_FLAG_WAIT_CLEAR_ALL) {
        f->pattern = 0;
    }

    if (result_addr != 0) {
        uint64_t* out = (uint64_t*)vm_to_host(result_addr);
        *out = bswap64(result);
    }

#ifdef _WIN32
    LeaveCriticalSection(&f->lock);
#else
    pthread_mutex_unlock(&f->lock);
#endif

    return CELL_OK;
}

int64_t sys_event_flag_set(ppu_context* ctx)
{
    uint32_t flag_id = LV2_ARG_U32(ctx, 0);
    uint64_t bitpat  = LV2_ARG_U64(ctx, 1);

    { static int _n=0; if(PS3_LOG_FIRST(_n, 200)) fprintf(stderr,"[evt] flag_set(flag=%u bits=0x%llX)\n",
        flag_id,(unsigned long long)bitpat); }

    if (flag_id == 0 || flag_id > SYS_EVENT_FLAG_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_event_flag_info* f = &g_sys_event_flags[flag_id - 1];
    if (!f->active)
        return (int64_t)(int32_t)CELL_ESRCH;

#ifdef _WIN32
    EnterCriticalSection(&f->lock);
    f->pattern |= bitpat;
    WakeAllConditionVariable(&f->cv);
    LeaveCriticalSection(&f->lock);
#else
    pthread_mutex_lock(&f->lock);
    f->pattern |= bitpat;
    pthread_cond_broadcast(&f->cv);
    pthread_mutex_unlock(&f->lock);
#endif

    return CELL_OK;
}

/* YDKJ diag (YDKJ_CRI_WAKE): the cri_mpv SPU task completes but the SPU->PPU
 * completion (cellSpursEventFlagSet) isn't propagated, so the game blocks in
 * event_flag_wait forever (black screen). As a probe, set all bits on every
 * active event flag with a waiter -> wake any completion-waiter, to see if the
 * game then advances to draw content. Blunt; identifies the gate, not a real fix. */
void ydkj_wake_all_event_flags(void)
{
    for (int i = 0; i < SYS_EVENT_FLAG_MAX; i++) {
        sys_event_flag_info* f = &g_sys_event_flags[i];
        if (!f->active) continue;
#ifdef _WIN32
        EnterCriticalSection(&f->lock);
        f->pattern |= 0xFFFFFFFFFFFFFFFFull;
        WakeAllConditionVariable(&f->cv);
        LeaveCriticalSection(&f->lock);
#else
        pthread_mutex_lock(&f->lock);
        f->pattern |= 0xFFFFFFFFFFFFFFFFull;
        pthread_cond_broadcast(&f->cv);
        pthread_mutex_unlock(&f->lock);
#endif
    }
}

int64_t sys_event_flag_clear(ppu_context* ctx)
{
    uint32_t flag_id = LV2_ARG_U32(ctx, 0);
    uint64_t bitpat  = LV2_ARG_U64(ctx, 1);

    if (flag_id == 0 || flag_id > SYS_EVENT_FLAG_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_event_flag_info* f = &g_sys_event_flags[flag_id - 1];
    if (!f->active)
        return (int64_t)(int32_t)CELL_ESRCH;

#ifdef _WIN32
    EnterCriticalSection(&f->lock);
    f->pattern &= bitpat;  /* PS3 clear: AND with bitpat (clear bits that are 0 in bitpat) */
    LeaveCriticalSection(&f->lock);
#else
    pthread_mutex_lock(&f->lock);
    f->pattern &= bitpat;
    pthread_mutex_unlock(&f->lock);
#endif

    return CELL_OK;
}

int64_t sys_event_flag_get(ppu_context* ctx)
{
    uint32_t flag_id  = LV2_ARG_U32(ctx, 0);
    uint32_t out_addr = LV2_ARG_PTR(ctx, 1);

    if (flag_id == 0 || flag_id > SYS_EVENT_FLAG_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_event_flag_info* f = &g_sys_event_flags[flag_id - 1];
    if (!f->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    uint64_t pattern;
#ifdef _WIN32
    EnterCriticalSection(&f->lock);
    pattern = f->pattern;
    LeaveCriticalSection(&f->lock);
#else
    pthread_mutex_lock(&f->lock);
    pattern = f->pattern;
    pthread_mutex_unlock(&f->lock);
#endif

    if (out_addr != 0) {
        uint64_t* out = (uint64_t*)vm_to_host(out_addr);
        *out = bswap64(pattern);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 * -----------------------------------------------------------------------*/
void sys_event_init(lv2_syscall_table* tbl)
{
    memset(g_sys_event_queues, 0, sizeof(g_sys_event_queues));
    memset(g_sys_event_ports,  0, sizeof(g_sys_event_ports));
    memset(g_sys_event_flags,  0, sizeof(g_sys_event_flags));

#ifdef _WIN32
    InitOnceExecuteOnce(&s_evt_table_lock_once, evt_table_lock_init, NULL, NULL);
#endif

    /* Event queues */
    lv2_syscall_register(tbl, SYS_EVENT_QUEUE_CREATE,      sys_event_queue_create);
    lv2_syscall_register(tbl, SYS_EVENT_QUEUE_DESTROY,     sys_event_queue_destroy);
    lv2_syscall_register(tbl, SYS_EVENT_QUEUE_RECEIVE,     sys_event_queue_receive);
    lv2_syscall_register(tbl, SYS_EVENT_QUEUE_TRYRECEIVE,  sys_event_queue_tryreceive);
    lv2_syscall_register(tbl, SYS_EVENT_QUEUE_DRAIN,       sys_event_queue_drain);

    /* Event ports */
    lv2_syscall_register(tbl, SYS_EVENT_PORT_CREATE,        sys_event_port_create);
    lv2_syscall_register(tbl, SYS_EVENT_PORT_DESTROY,       sys_event_port_destroy);
    lv2_syscall_register(tbl, SYS_EVENT_PORT_CONNECT_LOCAL, sys_event_port_connect_local);
    lv2_syscall_register(tbl, SYS_EVENT_PORT_DISCONNECT,    sys_event_port_disconnect);
    lv2_syscall_register(tbl, SYS_EVENT_PORT_SEND,          sys_event_port_send);

    /* Event flags */
    lv2_syscall_register(tbl, SYS_EVENT_FLAG_CREATE,   sys_event_flag_create);
    lv2_syscall_register(tbl, SYS_EVENT_FLAG_DESTROY,  sys_event_flag_destroy);
    lv2_syscall_register(tbl, SYS_EVENT_FLAG_WAIT,     sys_event_flag_wait);
    lv2_syscall_register(tbl, SYS_EVENT_FLAG_TRYWAIT,  sys_event_flag_trywait);
    lv2_syscall_register(tbl, SYS_EVENT_FLAG_SET,      sys_event_flag_set);
    lv2_syscall_register(tbl, SYS_EVENT_FLAG_CLEAR,    sys_event_flag_clear);
    lv2_syscall_register(tbl, SYS_EVENT_FLAG_GET,      sys_event_flag_get);
}
