/*
 * ps3recomp - cellSpurs HLE implementation
 *
 * Provides the SPURS management API so games can call SPU task/workload
 * functions without crashing.  Full SPU execution requires recompiling
 * SPU programs; this layer provides the scheduling and management APIs.
 *
 * Tasks and workloads are tracked.  If a game provides PPU fallback
 * callbacks, those can be invoked through the task submission path.
 */

#include "cellSpurs.h"
#include "../../runtime/spu/spu_task2.h"
#include "../../runtime/platform/win32_compat.h"
#include "../../runtime/ps3_log.h"
#include "spu_workload.h"   /* SPU image -> lifted-entry dispatch (runtime/spu) */
#include "spu_coherency.h"  /* spu_coh_watch: the request-line store wake */
#include "spurs_taskset.h"  /* REAL BE CellSpursTaskset layout builders (fork Option-B) */
#include "spurs_lane_count.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base (guest mem) */
#include "ps3emu/ps3_tprof.h"    /* PS3_TPROF: in-process samples of the SPU workers */
#include "ps3emu/ps3_ftrace.h"   /* PS3_FTRACE: SPURS SPU busy spans */
#include "ps3emu/ps3_trace.h"    /* PS3RECOMP_TRACE: policy module quanta */
#include <stdio.h>
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include <stdint.h>
#include "ps3emu/log_first.h"
#include "ps3emu/nid.h"         /* ps3_compute_nid: context-handler registration */

/* Bridge the real (BE) taskset EA + selected taskId from CreateTask to the image-22
 * SPU dispatch (spu_workload.c), so spurs_pm_build_context can build the leaf's
 * SpursTasksetContext from the real taskset. Set right before dispatch_async (the PPU
 * create path is sequential here). Gated by YDKJ_REAL_TASKSET in the dispatch. */
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid     = 0;
uint32_t g_ydkj_real_spurs_ea   = 0;   /* real CellSpurs instance EA (for the taskset-policy handoff) */

/* Generic HLE adapter passes GUEST addresses; translate pointer args. CellSpurs
 * is treated opaquely by the game (passed back as a handle), so translating the
 * pointer is enough here. */
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif
#include "ps3emu/thread_name.h"

/* ---------------------------------------------------------------------------
 * Internal workload tracking
 * -----------------------------------------------------------------------*/

typedef struct {
    int         in_use;
    const void* pm;            /* policy-module image EA (guest) */
    u32         sizePm;
    u64         data;          /* workload data (e.g. joblist EA) */
    u32         spurs_ea;      /* owning CellSpurs instance EA */
    u8          priority[CELL_SPURS_MAX_SPU];
    u32         minContention;
    u32         maxContention;
    u32         readyCount;
    int         started;       /* its SPU program has been dispatched        */
} SpursWorkload;

typedef struct {
    int         in_use;
    u32         id;
    int         active;
    int         completed;
    s32         exitCode;
    void*       entryPoint;
    u64         argA;
} SpursTask;

/* Global workload table (per-SPURS instance in a real system, simplified).
 * A CellSpurs2 instance has 32 workloads, a CellSpurs one 16. */
#define SPURS_MAX_WID 32
static SpursWorkload s_workloads[SPURS_MAX_WID];
static SpursTask     s_tasks[CELL_SPURS_MAX_TASK];
static u32           s_next_task_id = 0;

/* ---------------------------------------------------------------------------
 * Event flag sync side table
 *
 * The CellSpursEventFlag itself is 128 bytes of GAME-owned guest memory in
 * the REAL big-endian kernel layout (see EF_* offsets below) — the SPU side
 * (lifted task-library code) reads/writes it with DMA + atomics, so the PPU
 * HLE must operate on the same guest bytes, never a host struct. This side
 * table (keyed by guest EA) only adds the host mutex + condvar used to block
 * and wake PPU waiters.
 * -----------------------------------------------------------------------*/
#define MAX_EVENT_FLAGS 64

typedef struct {
    uint32_t            ea;      /* guest EA of the 128-byte flag */
#ifdef _WIN32
    CRITICAL_SECTION    cs;
    CONDITION_VARIABLE  cv;
#else
    pthread_mutex_t     mtx;
    pthread_cond_t      cond;
#endif
    int                 initialized;
} EventFlagSync;

static EventFlagSync s_ef_sync[MAX_EVENT_FLAGS];

/* PPU threads inside cellSpursEventFlagWait. The SPU sets a flag with
 * GETLLAR/PUTLLC on the guest struct, which never touched the waiter's
 * condition variable, so every wait ran out its 2 ms poll: FMOD's mixer waits
 * on its SPU task once or twice per 5.3 ms audio block, fell behind, and
 * GH3's songs played ~60% silence (heard as static). */
static volatile long s_ef_ppu_waiters;
static void ef_line_committed(uint32_t line)
{
    if (!s_ef_ppu_waiters) return;
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        EventFlagSync* s = &s_ef_sync[i];
        if (!s->initialized || (s->ea & ~127u) != line) continue;
        /* Take the waiter's lock so the wake cannot fall between its check of
         * the flag and its sleep. Caller holds no lock-line lock. */
#ifdef _WIN32
        EnterCriticalSection(&s->cs); WakeAllConditionVariable(&s->cv); LeaveCriticalSection(&s->cs);
#else
        pthread_mutex_lock(&s->mtx); pthread_cond_broadcast(&s->cond); pthread_mutex_unlock(&s->mtx);
#endif
    }
}

static EventFlagSync* ef_sync_find(uint32_t ea)
{
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        if (s_ef_sync[i].initialized && s_ef_sync[i].ea == ea)
            return &s_ef_sync[i];
    }
    return NULL;
}

static void spurs_commit_hook(uint32_t line);
static void spurs_line_committed(uint32_t line);
/* libs/video/rsx_commands.c: an RSX semaphore release into main memory. */
extern void (*g_rsx_main_release_hook)(uint32_t line);
static EventFlagSync* ef_sync_alloc(uint32_t ea)
{
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        if (!s_ef_sync[i].initialized) {
            s_ef_sync[i].ea = ea;
            { extern void (*g_spu_line_commit_hook)(uint32_t);
              g_spu_line_commit_hook = spurs_commit_hook;
              g_rsx_main_release_hook = spurs_line_committed; }
#ifdef _WIN32
            InitializeCriticalSection(&s_ef_sync[i].cs);
            InitializeConditionVariable(&s_ef_sync[i].cv);
#else
            pthread_mutex_init(&s_ef_sync[i].mtx, NULL);
            pthread_cond_init(&s_ef_sync[i].cond, NULL);
#endif
            s_ef_sync[i].initialized = 1;
            return &s_ef_sync[i];
        }
    }
    return NULL;
}

/* Lenient lookup: a flag touched before we saw its Initialize (alternate init
 * paths, e.g. taskset2) still gets a sync slot instead of an error. */
static EventFlagSync* ef_sync_get(uint32_t ea)
{
    EventFlagSync* s = ef_sync_find(ea);
    if (!s) {
        s = ef_sync_alloc(ea);
        if (s)
            fprintf(stderr, "[cellSpurs] event flag 0x%08X used before Initialize "
                            "-- sync slot auto-allocated\n", ea);
    }
    return s;
}

static void ef_sync_free(EventFlagSync* sync)
{
    if (!sync) return;
#ifdef _WIN32
    DeleteCriticalSection(&sync->cs);
    /* CONDITION_VARIABLE has no destroy on Windows */
#else
    pthread_mutex_destroy(&sync->mtx);
    pthread_cond_destroy(&sync->cond);
#endif
    sync->ea = 0;
    sync->initialized = 0;
}

static inline void ef_lock(EventFlagSync* s)
{
#ifdef _WIN32
    EnterCriticalSection(&s->cs);
#else
    pthread_mutex_lock(&s->mtx);
#endif
}

static inline void ef_unlock(EventFlagSync* s)
{
#ifdef _WIN32
    LeaveCriticalSection(&s->cs);
#else
    pthread_mutex_unlock(&s->mtx);
#endif
}

/* Returns 1 if signaled, 0 if it timed out after `ms`. */
static inline int ef_wait_timed(EventFlagSync* s, unsigned ms)
{
#ifdef _WIN32
    return SleepConditionVariableCS(&s->cv, &s->cs, ms) ? 1 : 0;
#else
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(&s->cond, &s->mtx, &ts) == 0 ? 1 : 0;
#endif
}

static inline void ef_broadcast(EventFlagSync* s)
{
#ifdef _WIN32
    WakeAllConditionVariable(&s->cv);
#else
    pthread_cond_broadcast(&s->cond);
#endif
}

/* ---------------------------------------------------------------------------
 * REAL CellSpursEventFlag guest layout (128 bytes, big-endian; RPCS3
 * cellSpurs.h is the reference). The SPU task library manipulates this exact
 * layout with GETLLAR/PUTLLC, so every PPU-side access goes through vm_*.
 * -----------------------------------------------------------------------*/
#define EF_EVENTS            0x00u  /* be u16: the event bits */
#define EF_SPU_PENDING_RECV  0x02u  /* be u16: slot bits with met conditions */
#define EF_PPU_WAIT_MASK     0x04u  /* be u16: blocked PPU thread's mask */
#define EF_PPU_WAIT_SLOTMODE 0x06u  /* u8: hi4 = wait slot, lo4 = wait mode */
#define EF_PPU_PENDING_RECV  0x07u  /* u8: 1 when the PPU waiter's cond met */
#define EF_SPU_USED_SLOTS    0x08u  /* be u16: wait slots in use (bit 0x8000>>s) */
#define EF_SPU_WAIT_MODE     0x0Au  /* be u16: per-slot mode (1 = AND) */
#define EF_SPU_PORT          0x0Cu  /* u8 */
#define EF_IS_IWL            0x0Du  /* u8: addr is the SPURS instance, not a taskset */
#define EF_DIRECTION         0x0Eu  /* u8: CELL_SPURS_EVENT_FLAG_* direction */
#define EF_CLEAR_MODE        0x0Fu  /* u8: 0 = AUTO, 1 = MANUAL */
#define EF_SPU_WAIT_MASK_ARR 0x10u  /* be u16 [16]: per-slot wait masks */
#define EF_PENDING_RECV_EVT  0x30u  /* be u16 [16]: events handed to waiters */
#define EF_WAITING_TASK_ID   0x50u  /* u8 [16]: waiting task ids */
#define EF_WAITING_WKL_ID    0x60u  /* u8 [16]: waiting workload ids */
#define EF_ADDR              0x70u  /* be u64: the owner, see isIwl */
#define EF_EVENT_PORT_ID     0x78u  /* be u32 */
#define EF_EVENT_QUEUE_ID    0x7Cu  /* be u32 */
#define EF_GUEST_SIZE        0x80u

/* Layer-2 hook: wake an SPU task that registered a wait slot and slept via
 * the taskset syscall. Implemented in runtime/spu (task park/wake); the
 * event-flag core only reports WHO must wake. */
extern void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);

/* Core Set protocol on the guest struct (sync lock held). Mirrors the real
 * kernel/RPCS3 semantics: satisfy registered SPU-task wait slots (slot s uses
 * bit 0x8000>>s in the used/pending/mode words), hand each its received
 * events, auto-clear consumed bits, then signal the tasks. PPU waiters are
 * poll-based here (ef_wait_timed ticks re-check EF_EVENTS), so no PPU
 * wait-slot registration is needed — and deliberately NOT written, so the
 * SPU-side lifted Set code takes its "no PPU waiter" path and simply ORs
 * bits that our poll then observes. */
/* The flag struct is ONE 128-byte line the SPU task library updates with
 * GETLLAR/PUTLLC. A PPU read-modify-write of it must hold the lock-line lock
 * for its whole span, or a PUTLLC landing between the read and the write is
 * silently undone: an SPU wait registered there is lost, nothing ever signals
 * the task, and its PPU partner blocks for good (GH3: FMOD's mixer deadlocked
 * at boot in 1 run of ~4). Raw accesses inside: vm_write16 would take the
 * same (non-recursive) lock. The end notifies reserving SPUs, under the lock
 * as spu_coh_notify_write expects. */
extern void spu_lockline_lock(void);
extern void spu_lockline_unlock(void);
extern int  spu_coh_is_reserved(uint32_t);
extern void spu_coh_notify_write(uint32_t);
static inline u16 ef_r16(uint32_t a) { const uint8_t* p = vm_base + a; return (u16)((p[0] << 8) | p[1]); }
static inline void ef_w16(uint32_t a, u16 v) { uint8_t* p = vm_base + a; p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
/* A plain store, for use under spu_lockline_lock: vm_write32 takes that lock
 * itself when an SPU holds a reservation on the line, and it is not recursive. */
static inline void ef_w32(uint32_t a, u32 v)
{
    uint8_t* p = vm_base + a;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void ef_line_end(uint32_t ea)
{
    if (spu_coh_is_reserved(ea & ~127u)) spu_coh_notify_write(ea & ~127u);
    spu_lockline_unlock();
}

/* The taskset of a task asleep on something the whole instance shares (an event
 * flag or LFQueue without a taskset of its own). Such an object records the
 * sleeper's workload, and a taskset is the argument of its workload. */
static u32 wkl_info_off(u32 wid);
static u32 spurs_sleeper_taskset(u32 spurs_ea, u32 wid)
{
    return wid < 32u ? vm_read32(spurs_ea + wkl_info_off(wid) + 0x0C) : 0u;
}

static void spurs_ef_set_locked(uint32_t ea, u16 bits)
{
    spu_lockline_lock();
    u16 events        = ef_r16(ea + EF_EVENTS);
    u16 used          = (u16)(ef_r16(ea + EF_SPU_USED_SLOTS) &
                              ~ef_r16(ea + EF_SPU_PENDING_RECV));
    u16 waitmode      = ef_r16(ea + EF_SPU_WAIT_MODE);
    u16 eventsToClear = 0;
    u16 pendingRecv   = 0;

    for (int s = 0; s < CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS; s++) {
        u16 bit = (u16)(0x8000u >> s);
        if (!(used & bit)) continue;
        u16 mask = ef_r16(ea + EF_SPU_WAIT_MASK_ARR + 2u * s);
        u16 rel  = (u16)((events | bits) & mask);
        int mode_and = (waitmode & bit) != 0;
        if ((mask & ~rel) == 0 || (!mode_and && rel != 0)) {
            eventsToClear |= rel;
            pendingRecv   |= bit;
            ef_w16(ea + EF_PENDING_RECV_EVT + 2u * s, rel);
        }
    }

    events = (u16)(events | bits);
    if (pendingRecv) {
        ef_w16(ea + EF_SPU_PENDING_RECV,
               (u16)(ef_r16(ea + EF_SPU_PENDING_RECV) | pendingRecv));
        if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO)
            events = (u16)(events & ~eventsToClear);
    }
    ef_w16(ea + EF_EVENTS, events);
    ef_line_end(ea);   /* before signalling: signal_task takes its own locks */

    for (int s = 0; s < CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS; s++) {
        if (pendingRecv & (0x8000u >> s)) {
            uint32_t taskset_ea = (uint32_t)vm_read64(ea + EF_ADDR);
            if (vm_read8(ea + EF_IS_IWL))
                taskset_ea = spurs_sleeper_taskset(taskset_ea, vm_read8(ea + EF_WAITING_WKL_ID + s));
            u32 taskId = vm_read8(ea + EF_WAITING_TASK_ID + s);
            if (ps3_log_verbose())
                fprintf(stderr, "[cellSpurs] EventFlagSet 0x%08X satisfies SPU task "
                        "slot %d (taskset=0x%08X task=%u)\n", ea, s, taskset_ea, taskId);
            spu_taskset_signal_task(taskset_ea, taskId);
        }
    }

    /* SPURS_EF_WAKE_PARKED: a task that parked in WAIT_SIGNAL WITHOUT registering
     * a wait slot in this flag is unreachable by the loop above, which only
     * signals slots present in `used`. YDKJ CRI tasks do exactly that, so a
     * PPU->SPU Set (direction 2) delivered nothing and they slept forever. Same
     * failure class canersaka documented for SPURS queues in Yakuza Dead Souls:
     * the HLE woke only its host condvar, which lifted SPU tasks never wait on.
     * Signalling a task that was not waiting on THIS flag is safe -- signals are
     * latched in guest state and every wait loop re-checks its own predicate. */
    /* Record the bits this Set owes the task waiting on (flag - 0x80),
     * unconditionally. Gating this on EF_DIRECTION made delivery depend on
     * Initialize having already run, and the CRI flags are Set before that --
     * so the post silently never happened. An unclaimed post is harmless: it is
     * only ever consumed by a task that names this exact object in its wait. */
    if (ea > 0x80u) {
        uint32_t obj = ea - 0x80u;
        /* Write NOW *and* record for consume time. The two orderings are both
         * real and neither alone is enough: if the task has not read yet the
         * immediate write is what it sees, and if it is parked (or took the
         * latched-wake path and never parked at all) the WAIT_SIGNAL handler
         * replays it just before returning. Writing the same bits twice is
         * idempotent, so covering both costs nothing and removes the race that
         * made this fire in only 1 of 4 runs. */
        { static int s_od = -1;
          if (s_od < 0) s_od = getenv("SPURS_EF_OBJ_DELIVER") ? 1 : 0;
          if (s_od) {
              vm_write16(obj + EF_EVENTS, bits);
              for (uint32_t s = 0; s < 16; s++)
                  vm_write16(obj + EF_PENDING_RECV_EVT + 2u * s, bits);
          } }
        { extern void spu_ef_bits_post(uint32_t, uint16_t);
          spu_ef_bits_post(obj, bits); }
    }
    if (!pendingRecv) {
        static int s_wp = -1;
        if (s_wp < 0) s_wp = getenv("SPURS_EF_WAKE_PARKED") ? 1 : 0;

        if (s_wp && vm_read8(ea + EF_DIRECTION) == 2) {
            uint32_t taskset_ea = (uint32_t)vm_read64(ea + EF_ADDR);
            /* The task waiting for THIS flag parked on object (flag - 0x80):
             * YDKJ CRI obj 0x006B4500/4780/4A00 <-> flag 0x006B4580/4800/4A80.
             * Fall back to any parked task of the taskset if none matches. */
            extern int spu_taskset_signal_parked_obj(uint32_t, uint32_t);

            int woke = spu_taskset_signal_parked_obj(taskset_ea, ea - 0x80u);
            if (!woke) woke = spu_taskset_signal_parked_obj(taskset_ea, 0);
            if (!woke) {   /* nobody parked yet -- do not lose the wakeup */
                extern void spu_taskset_latch_wake(uint32_t);
                spu_taskset_latch_wake(taskset_ea);
            }
            static int _n = 0;
            if (woke && PS3_LOG_FIRST(_n, 12))
                fprintf(stderr, "[cellSpurs] EventFlagSet 0x%08X woke %d parked "
                                "task(s) on taskset 0x%08X (no wait slot)\n",
                        ea, woke, taskset_ea);
        }
    }
}

/* SPU-side entry (Layer 2): a task's flag Set arriving via the taskset
 * syscall or a runtime bridge. Same protocol, takes the lock itself. */
void spurs_ef_set_from_spu(uint32_t flag_ea, uint16_t bits)
{
    EventFlagSync* sync = ef_sync_get(flag_ea);
    if (!sync) return;
    ef_lock(sync);
    spurs_ef_set_locked(flag_ea, (u16)bits);
    ef_broadcast(sync);
    ef_unlock(sync);
}

/* =========================================================================
 * SPURS core
 *
 * The CellSpurs instance (0x2000 bytes of GAME-owned guest memory) is real
 * shared state: the game's engine pokes it with INLINED atomics (readyCount
 * stores, signal bits) and the policy modules DMA it from the SPU side. So
 * it must hold the REAL big-endian kernel layout — never a host struct.
 * Verified offsets (RPCS3 cellSpurs.h contract):
 *   +0x00 wklReadyCount1[16] (u8/wid)   +0x80 wklState1[16] (u8: 2=runnable)
 *   +0x10 wklIdleSpuCount[16]           +0x90 wklStatus1[16]
 *   +0x20 wklCurrentContention[16]      +0xA0 wklEvent1[16]
 *   +0x40 wklMinContention[16]          +0xB0 wklEnabled (be u32, bit 31-wid)
 *   +0x50 wklMaxContention[16]          +0xBD sysSrvMsgUpdateWorkload (u8)
 *   +0x60 wklFlag (16B, flag u32 @+0x6C) +0xB00 wklInfo1[16] (32B each:
 *   +0x70 wklSignal1 (be u16)                  addr u64, arg u64, size u32,
 *   +0x76 nSpus (u8)                           uniqueId u8, prio[8] @+0x18)
 *   +0x77 wklFlagReceiver (u8, 0xFF = none)
 * Our own bookkeeping lives in a host side-table keyed by instance EA.
 * A host "kernel" thread per instance polls readyCount/signal and runs the
 * workload's policy module (spurs_policy.c) — the virtual SPU.
 * =====================================================================*/
enum {
    SPURS_WKL_READY1   = 0x00,
    SPURS_WKL_IDLE2    = 0x10,
    SPURS_WKL_CURCONT  = 0x20,
    SPURS_WKL_MINCONT  = 0x40,
    SPURS_WKL_MAXCONT  = 0x50,
    SPURS_WKL_FLAG     = 0x60,
    SPURS_WKL_FLAG_WORD = 0x6C,   /* CellSpursWorkloadFlag.flag */
    SPURS_WKL_FLAG_RECV = 0x77,   /* wklFlagReceiver */
    SPURS_WKL_SIGNAL1  = 0x70,
    SPURS_NSPUS        = 0x76,
    SPURS_WKL_STATE1   = 0x80,
    SPURS_WKL_ENABLED  = 0xB0,
    SPURS_SYSSRV_MSG   = 0xBD,
    SPURS_WKL_INFO1    = 0xB00,
    SPURS_WKL_INFO_SZ  = 0x20,
    /* CellSpurs2's second workload set (wid 16-31), and the flag that says
     * it is there. */
    SPURS_FLAGS1       = 0x74,   /* u8 */
    SPURS_SF1_32_WORKLOADS = 0x40,
    SPURS_WKL_SIGNAL2  = 0x78,   /* be u16, bit 15-(wid-16) */
    SPURS_WKL_STATE2   = 0xC0,
    SPURS_WKL_INFO2    = 0x1000,
    /* CELL_SPURS_SIZE = 4096 (SDK cell/spurs/types.h). The 8192-byte variant
     * is CellSpurs2, which only cellSpursInitializeWithAttribute2 is handed:
     * clearing 0x2000 for a CellSpurs overran LBP's 4KB heap block and
     * corrupted the allocator (abort in the job pump's first object
     * destruction). */
    SPURS_INST_SIZE    = 0x1000,
    SPURS_INST2_SIZE   = 0x2000,
};

#define MAX_SPURS_INST 4
struct SpursInst;
struct SpursPmSlot {
    struct SpursInst* instance;
    u32 spu_num, wid, ea, pm_size;
    spu_lifted_entry_fn fn;
    int image_id, host_priority, busy;
    const uint8_t* pm;
    u64 data;
    HANDLE thread;
    /* PS3RECOMP_SPURS_WORKER_WAKE=1: this worker's own wake, so a dispatch
     * wakes only the slot it filled (spurs_worker_cv). */
    CONDITION_VARIABLE wake;
};
static struct SpursInst {
    u32 ea, nspus;
    char prefix[16];
    int kernel_live, stopping, starting;
    int kick;   /* something changed since the coordinator last looked; under kick_lock */
    SRWLOCK kick_lock;            /* innermost: nothing else is locked under it */
    CONDITION_VARIABLE kick_cv;   /* the coordinator sleeps here */
    SRWLOCK lock;
    CONDITION_VARIABLE wake;
    HANDLE coordinator;
    struct SpursPmSlot slots[6];
    u8 active[SPURS_MAX_WID], idle[SPURS_MAX_WID];
    u8 is2;   /* CellSpurs2: 32 workloads */
    u32 cursor, pass_no;
    /* PS3RECOMP_SPURS_STORE_WAKE=1: a coherence watch on the request line
     * while the scheduler runs (spurs_request_line_written). */
    spu_coh_watch request_watch;
    int request_watched;
} s_inst[MAX_SPURS_INST];
static SRWLOCK s_inst_directory_lock = SRWLOCK_INIT;

/* An SPU raises a workload request the way the PPU does, with an atomic on the
 * instance's first line (the ready counts, the workload flag and the signal
 * bits all live there). The PUTLLC woke nobody, so the coordinator found the
 * request only on its next timed pass, up to a millisecond later, with idle
 * SPUs meanwhile. Wake it on every committed write to that line; a write that
 * raised nothing costs one pass that only looks at requested workloads.
 *
 * The hook does not take si->lock (an SPU must not wait out a coordinator
 * pass). The flag has a lock of its own instead, and the coordinator checks it
 * and falls asleep under that lock, so a commit is either seen by the check or
 * wakes the sleeper. Without it a commit between the two woke nobody, and the
 * request waited for the next timed pass, up to 4 ms with every SPU idle. */
static void spurs_kick(struct SpursInst* si)
{
    AcquireSRWLockExclusive(&si->kick_lock);
    si->kick = 1;
    ReleaseSRWLockExclusive(&si->kick_lock);
    WakeConditionVariable(&si->kick_cv);
}
static void spurs_line_committed(uint32_t line)
{
    for (int i = 0; i < MAX_SPURS_INST; i++) {
        struct SpursInst* si = &s_inst[i];
        const u32 ea = __atomic_load_n(&si->ea, __ATOMIC_ACQUIRE);
        if (!ea || (ea & ~127u) != line || !__atomic_load_n(&si->kernel_live, __ATOMIC_ACQUIRE))
            continue;
        spurs_kick(si);
    }
}
static void spurs_commit_hook(uint32_t line)
{
    ef_line_committed(line);
    spurs_line_committed(line);
}
/* PS3RECOMP_SPURS_STORE_WAKE=1 (default off; read before an instance's
 * threads start). A PPU raises a ready count, signal or workload flag with a
 * plain store or a store-conditional on the request line. Neither commits
 * through an SPU atomic, so neither reaches spurs_line_committed: the request
 * waits for the coordinator's next timed pass (about 1 ms) with every SPU idle.
 * With the switch on, the scheduler keeps a coherence watch (spu_coh_watch_add)
 * on the request line while it runs, and every real write to the line -- a PPU
 * store or CAS, an MFC put, an SPU atomic, a host store through the coherent
 * paths -- calls this, under the lock-line lock. It only sets the kick and
 * wakes the coordinator, which re-reads the guest bytes as on any pass: a wake
 * hint, no guest state. Writes the scheduler makes itself (the consumed
 * request, the current contention) are skipped through a thread-local flag,
 * so a dispatch doesn't schedule a second, empty pass. */
static int s_spurs_store_wake = -1;
static SPU_THREAD_LOCAL int t_spurs_scheduler_write;
static void spurs_request_line_written(void* opaque)
{
    struct SpursInst* si = (struct SpursInst*)opaque;
    if (!t_spurs_scheduler_write) spurs_kick(si);
}
static void spurs_request_watch(struct SpursInst* si, int on)
{
    spu_lockline_lock();
    if (on && !si->request_watched)
        spu_coh_watch_add(&si->request_watch, si->ea, spurs_request_line_written, si);
    else if (!on && si->request_watched)
        spu_coh_watch_remove(&si->request_watch);
    si->request_watched = on;
    spu_lockline_unlock();
}
static SRWLOCK s_workload_registry_lock = SRWLOCK_INIT;

static s32 spurs_scheduler_start(struct SpursInst* si);
static s32 spurs_scheduler_stop(struct SpursInst* si, u32 ea);
static void spurs_scheduler_retire(u32 ea);
static void spurs_scheduler_forget(u32 wid);

/* Where a workload's instance fields are. A CellSpurs2 keeps the second 16
 * workloads in fields of their own: readyCount in the idle-SPU bytes at 0x10,
 * state at 0xC0, the signal bits in the be u16 at 0x78, info at 0x1000. Its
 * current and maximum contention bytes each hold two 4-bit counts, wid & 15
 * in the low nibble and wid | 16 in the high one. This is libspurs' layout,
 * which both other God of War: Ascension ports arrived at as well; that title
 * adds 18 workloads, and the last two (EDGE2, RsxSync) were refused. */
static u32 wkl_ready_off(u32 wid)
{
    return wid < 16 ? SPURS_WKL_READY1 + wid : SPURS_WKL_IDLE2 + (wid - 16);
}
static u32 wkl_state_off(u32 wid)
{
    return wid < 16 ? SPURS_WKL_STATE1 + wid : SPURS_WKL_STATE2 + (wid - 16);
}
static u32 wkl_info_off(u32 wid)
{
    return wid < 16 ? SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ
                    : SPURS_WKL_INFO2 + (wid - 16) * SPURS_WKL_INFO_SZ;
}
static u32 wkl_signal_off(u32 wid) { return wid < 16 ? SPURS_WKL_SIGNAL1 : SPURS_WKL_SIGNAL2; }
static u16 wkl_signal_bit(u32 wid) { return (u16)(0x8000u >> (wid & 15)); }
/* Current (SPURS_WKL_CURCONT) or maximum (SPURS_WKL_MAXCONT) contention. */
static u8 wkl_count_get(u32 ea, u32 field, u32 wid, int is2)
{
    u8 b = vm_base[ea + field + (wid & 15)];
    if (!is2) return b;
    return wid < 16 ? (u8)(b & 0x0F) : (u8)(b >> 4);
}
static void wkl_count_set(u32 ea, u32 field, u32 wid, int is2, u32 v)
{
    u8* b = &vm_base[ea + field + (wid & 15)];
    if (!is2) *b = (u8)v;
    else if (wid < 16) *b = (u8)((*b & 0xF0) | (v & 0x0F));
    else *b = (u8)((*b & 0x0F) | ((v & 0x0F) << 4));
}

/* Pseudo ids of a SPURS instance's SPU threads: instance index and SPU number under a tag byte. */
#define SPURS_SPU_TID_BASE 0x70000000u
#define SPURS_SPU_TID(inst, spu) (SPURS_SPU_TID_BASE | ((u32)(inst) << 4) | (u32)(spu))

static struct SpursInst* spurs_inst_find(u32 ea)
{
    for (int i = 0; i < MAX_SPURS_INST; i++)
        if (__atomic_load_n(&s_inst[i].ea, __ATOMIC_ACQUIRE) == ea) return &s_inst[i];
    return NULL;
}

/* Lock a live instance before changing admission. The global table retains
 * its existing ID convention; its allocation lock prevents cross-instance reuse. */
static s32 spurs_api_lock(u32 ea, struct SpursInst** out)
{
    struct SpursInst* si = spurs_inst_find(ea);
    if (!si) return CELL_SPURS_CORE_ERROR_STAT;
    AcquireSRWLockExclusive(&si->lock);
    if (si->ea != ea || !si->kernel_live || si->stopping || si->starting) {
        ReleaseSRWLockExclusive(&si->lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    *out = si;
    return CELL_OK;
}
static void spurs_api_unlock(struct SpursInst* si)
{
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    spurs_kick(si);
    ReleaseSRWLockExclusive(&si->lock);
}

static DWORD WINAPI spurs_kernel_thread(LPVOID p);
static int spurs_guest_range_valid(u32 ea, u32 bytes);

static s32 spurs_initialize_common(u32 spurs_ea, u32 nspus, const char* prefix,
                                   u32 inst_size)
{
    if (!nspus || nspus > 6) return CELL_SPURS_CORE_ERROR_INVAL;
    AcquireSRWLockExclusive(&s_inst_directory_lock);
    struct SpursInst* si = spurs_inst_find(spurs_ea);
    if (!si) {
        for (int i = 0; i < MAX_SPURS_INST; i++)
            if (!__atomic_load_n(&s_inst[i].ea, __ATOMIC_ACQUIRE)) { si = &s_inst[i]; break; }
    }
    if (!si) { ReleaseSRWLockExclusive(&s_inst_directory_lock); return CELL_SPURS_CORE_ERROR_NOMEM; }

    AcquireSRWLockExclusive(&si->lock);
    if (si->kernel_live || si->stopping || si->starting) {
        ReleaseSRWLockExclusive(&si->lock);
        ReleaseSRWLockExclusive(&s_inst_directory_lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    si->starting = 1;
    si->kernel_live = 1; /* reserve this lifecycle before publishing guest memory */
    __atomic_store_n(&si->ea, spurs_ea, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&si->lock);
    ReleaseSRWLockExclusive(&s_inst_directory_lock);
    const u32 requested_lanes = nspus;
    if (nspus > 1) nspus = spurs_lane_count(nspus, getenv("SPURS_LANES"));
    si->nspus = nspus;
    memset(si->prefix, 0, sizeof(si->prefix));
    if (prefix) memcpy(si->prefix, prefix, 15);

    /* Real BE instance: zero it, then the few live fields. (The global
     * workload table is NOT wiped here — the title may init several SPURS
     * instances before adding workloads to any of them.) */
    memset(vm_base + spurs_ea, 0, inst_size);
    *(vm_base + spurs_ea + SPURS_NSPUS) = (u8)si->nspus;
    vm_write64(spurs_ea + SPURS_WKL_FLAG, 0xFFFFFFFFFFFFFFFFull); /* no receiver */
    vm_write32(spurs_ea + SPURS_WKL_FLAG_WORD, 0xFFFFFFFFu);      /* flag not raised */
    *(vm_base + spurs_ea + SPURS_WKL_FLAG_RECV) = 0xFF;
    /* SPU code tests SF1_32_WORKLOADS before it looks a wid >= 16 up. */
    si->is2 = inst_size == SPURS_INST2_SIZE;
    if (si->is2) *(vm_base + spurs_ea + SPURS_FLAGS1) |= SPURS_SF1_32_WORKLOADS;

    s32 start_rc = spurs_scheduler_start(si);
    AcquireSRWLockExclusive(&si->lock);
    si->starting = 0;
    if (start_rc) __atomic_store_n(&si->ea, 0, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&si->lock);
    if (start_rc) return start_rc;
    printf("[cellSpurs] Initialize%s \"%s\" ea=0x%08X nSpus=%u requested=%u (real BE instance + kernel poll)\n",
           inst_size == SPURS_INST2_SIZE ? "2" : "", si->prefix, spurs_ea,
           si->nspus, requested_lanes);
    return CELL_OK;
}

s32 cellSpursInitialize(CellSpurs* spurs, s32 nSpus, s32 spuPriority,
                        s32 ppuPriority, u8 exitIfNoWork)
{
    (void)spuPriority; (void)ppuPriority; (void)exitIfNoWork;
    if (!spurs)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return spurs_initialize_common((u32)(uintptr_t)spurs, (u32)nSpus, NULL, SPURS_INST_SIZE);
}

s32 cellSpursInitializeWithAttribute(CellSpurs* spurs,
                                     const CellSpursAttribute* attr)
{
    if (!spurs || !attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    u32 spurs_ea = (u32)(uintptr_t)spurs;
    attr = GUEST_PTR(attr, const CellSpursAttribute*);
    return spurs_initialize_common(spurs_ea, attr->nSpus, (const char*)attr->prefix,
                                   SPURS_INST_SIZE);
}

/* The CellSpurs2 form (8192 bytes), with 32 workload slots instead of 16
 * (wkl_ready_off and its neighbours). */
s32 cellSpursInitializeWithAttribute2(CellSpurs* spurs,
                                      const CellSpursAttribute* attr)
{
    if (!spurs || !attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    u32 spurs_ea = (u32)(uintptr_t)spurs;
    if (spurs_ea & 0x7Fu) return CELL_SPURS_CORE_ERROR_ALIGN;
    if (!spurs_guest_range_valid(spurs_ea, SPURS_INST2_SIZE)) return CELL_SPURS_CORE_ERROR_INVAL;
    attr = GUEST_PTR(attr, const CellSpursAttribute*);
    return spurs_initialize_common(spurs_ea, attr->nSpus, (const char*)attr->prefix,
                                   SPURS_INST2_SIZE);
}

static void spurs_cancel_attached_queues(u32 spurs_ea);  /* defined with the queue table */

s32 cellSpursFinalize(CellSpurs* spurs)
{
    if (!spurs)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;

    struct SpursInst* si = spurs_inst_find((u32)(uintptr_t)spurs);
    if (!si) return CELL_SPURS_CORE_ERROR_STAT;
    s32 rc = spurs_scheduler_stop(si, (u32)(uintptr_t)spurs);
    if (rc) return rc; /* BUSY changes neither admission nor attached queues. */
    u32 ea = si->ea;
    spurs_policy_release_instance(ea);
    spurs_scheduler_retire(ea);
    spurs_cancel_attached_queues(ea);
    AcquireSRWLockExclusive(&si->lock);
    __atomic_store_n(&si->ea, 0, __ATOMIC_RELEASE);
    si->stopping = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_OK;
}

s32 cellSpursAttributeInitialize(CellSpursAttribute* attr, s32 nSpus,
                                 s32 spuPriority, s32 ppuPriority,
                                 u8 exitIfNoWork)
{
    (void)ppuPriority; (void)exitIfNoWork;

    if (!attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;

    /* `attr` is a GUEST address (generic HLE adapter passes r3 raw). */
    attr = GUEST_PTR(attr, CellSpursAttribute*);
    memset(attr, 0, sizeof(CellSpursAttribute));
    attr->nSpus = (nSpus > 0 && nSpus <= CELL_SPURS_MAX_SPU)
                  ? (u32)nSpus : 1;

    for (int i = 0; i < CELL_SPURS_MAX_SPU; i++)
        attr->spuPriority[i] = spuPriority;

    printf("[cellSpurs] AttributeInitialize(nSpus=%d)\n", nSpus);
    return CELL_OK;
}

/* The SDK's cellSpursAttributeInitialize() is an inline wrapper over this
 * internal export (NID 0x95180230), whose arguments are (attr, revision,
 * sdkVersion, nSpus, spuPriority, ppuPriority, exitIfNoWork). Reading them with
 * the public five-argument prototype took the revision (2) as nSpus, the SDK
 * version as spuPriority and the real nSpus as ppuPriority. */
s32 _cellSpursAttributeInitialize(CellSpursAttribute* attr, u32 revision,
                                  u32 sdkVersion, s32 nSpus, s32 spuPriority,
                                  s32 ppuPriority, u8 exitIfNoWork)
{
    (void)revision;
    (void)sdkVersion;
    return cellSpursAttributeInitialize(attr, nSpus, spuPriority,
                                        ppuPriority, exitIfNoWork);
}

s32 cellSpursAttributeSetNamePrefix(CellSpursAttribute* attr,
                                    const char* prefix, u32 size)
{
    if (!attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursAttribute*);
    const char* prefix_h = GUEST_PTR(prefix, const char*);

    if (prefix_h && size > 0) {
        u32 copyLen = size < sizeof(attr->prefix) ? size : sizeof(attr->prefix) - 1;
        memcpy(attr->prefix, prefix_h, copyLen);
        attr->prefix[copyLen] = '\0';
        attr->prefixSize = copyLen;
    }

    return CELL_OK;
}

s32 cellSpursAttributeSetSpuThreadGroupType(CellSpursAttribute* attr,
                                            s32 type)
{
    (void)type;
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return CELL_OK;
}

s32 cellSpursAttributeEnableSpuPrintfIfAvailable(CellSpursAttribute* attr)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return CELL_OK;
}

/* (attr, const u8 priority[8], u32 maxSpu, const bool isPreemptible[8]).
 * The system workload is the firmware's own service work (exception and trace
 * handling); the runtime has none to run, so enabling it changes nothing. */
s32 cellSpursAttributeEnableSystemWorkload(u64 attr_ea, u64 priority_ea, u32 maxSpu,
                                           u64 preemptible_ea)
{
    (void)maxSpu; (void)preemptible_ea;
    if (!attr_ea || !priority_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (attr_ea & 7u) return CELL_SPURS_CORE_ERROR_ALIGN;
    return CELL_OK;
}

s32 cellSpursGetNumSpuThread(const CellSpurs* spurs, u32* nThreads)
{
    if (!spurs || !nThreads)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    struct SpursInst* si = spurs_inst_find((u32)(uintptr_t)spurs);
    u32* nThreads_h = GUEST_PTR(nThreads, u32*);

    if (!si)
        return CELL_SPURS_CORE_ERROR_STAT;

    /* out-param is guest BE */
    vm_write32((u32)(uintptr_t)nThreads, si->nspus);
    (void)nThreads_h;
    return CELL_OK;
}

/* The instance keeps maxContention in one byte and no workload can occupy more
 * than CELL_SPURS_MAX_SPU SPUs, so larger values clamp: a bare (u8) cast turned
 * 256 into 0. */
static u32 spurs_clamp_contention(u32 c)
{
    return c > CELL_SPURS_MAX_SPU ? CELL_SPURS_MAX_SPU : c;
}

s32 cellSpursSetMaxContention(CellSpurs* spurs, CellSpursWorkloadId wid,
                              u32 maxContention)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    maxContention = spurs_clamp_contention(maxContention);
    s_workloads[wid].maxContention = maxContention;
    wkl_count_set(si->ea, SPURS_WKL_MAXCONT, wid, si->is2, maxContention);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursSetPriorities(CellSpurs* spurs, CellSpursWorkloadId wid,
                           const u8* priorities)
{
    if (!spurs || !priorities) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    const u8* priorities_h = GUEST_PTR(priorities, const u8*);
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    memcpy(s_workloads[wid].priority, priorities_h, CELL_SPURS_MAX_SPU);
    for (u32 sn = 0; sn < CELL_SPURS_MAX_SPU; sn++)
        vm_write8(si->ea + wkl_info_off(wid) + 0x18 + sn, priorities_h[sn]);
    spurs_api_unlock(si);
    return CELL_OK;
}

/* The lv2 event queues the app attached to SPURS, and the port we handed back.
 * A title may attach more than one (Tokyo Jungle attaches two), so keep them
 * all -- storing a single id let the second attach hide the first. */
#define MAX_SPURS_QUEUES 8
#define SPURS_EVENT_PORT 0u
extern int sys_event_queue_push_by_id(uint32_t queue_id, uint64_t source,
                                      uint64_t data1, uint64_t data2, uint64_t data3);
extern void sys_event_queue_cancel_by_id(uint32_t queue_id);
extern void sys_event_queue_uncancel_by_id(uint32_t queue_id);

static u32 s_spurs_event_queue[MAX_SPURS_QUEUES];
/* WHICH SPURS instance attached each queue. A title with more than one instance
 * -- Tokyo Jungle boots one for its data install and keeps a second for audio --
 * finalises them separately, and cancelling every queue on any Finalize kills
 * the surviving instance's queues too. That reads to the title as "the SPU
 * stopped answering": its sound engine's receives fail with ECANCELED and it
 * tears itself down. Cancel only the queues the instance being finalised owns. */
static u32 s_spurs_event_queue_owner[MAX_SPURS_QUEUES];
static int s_spurs_event_queue_n = 0;
static SRWLOCK s_spurs_queue_lock = SRWLOCK_INIT;
static u32 s_spurs_port_queue[64];

/* Release anyone blocked on the completion queues SPURS attached; see
 * cellSpursFinalize. */
static void spurs_cancel_attached_queues(u32 spurs_ea)
{
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    int keep = 0;
    for (int i = 0; i < s_spurs_event_queue_n; i++) {
        /* owner 0 means "attached before we tracked owners" -- cancel those on
         * any finalize, which is the old behaviour and the safe default. */
        u32 owner = s_spurs_event_queue_owner[i];
        if (spurs_ea == 0 || owner == 0 || owner == spurs_ea) {
            u32 q = s_spurs_event_queue[i];
            for (u32 p = 0; p < 64; p++)
                if (s_spurs_port_queue[p] == q) s_spurs_port_queue[p] = 0;
            sys_event_queue_cancel_by_id(q);
        } else {
            s_spurs_event_queue[keep]       = s_spurs_event_queue[i];
            s_spurs_event_queue_owner[keep] = owner;
            keep++;
        }
    }
    s_spurs_event_queue_n = keep;
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
}

/* SPU user-event port -> lv2 queue, for SPU code running under SPURS.
 *
 * A SPURS task signals the PPU with send_event(port, ...) exactly as a raw SPU
 * thread does, but there is no lv2 SPU thread group to hold the port binding,
 * so the lv2 delivery path had nowhere to look and dropped the event -- and
 * with it the ack the SPU then blocks on in SPU_RdInMbox. Havok's SPU task
 * stalls on the first physics step that way (port 2), and the PPU step waits
 * for it forever. */
uint32_t spurs_port_queue(uint32_t port)
{
    AcquireSRWLockShared(&s_spurs_queue_lock);
    u32 q = port < 64 ? s_spurs_port_queue[port] : 0;
    ReleaseSRWLockShared(&s_spurs_queue_lock);
    return q;
}

s32 cellSpursAttachLv2EventQueue(CellSpurs* spurs, u32 queue, u8* port,
                                 s32 isDynamic)
{
    if (!spurs || !port) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    /* KEEP the queue id. SPURS signals the application through the queue it
     * attaches here, and this discarded it -- so nothing SPURS ever did could
     * wake a thread sitting in sys_event_queue_receive on it. Tokyo Jungle
     * kicks its job chain and then blocks on exactly that receive. */
    if (queue && s_spurs_event_queue_n < MAX_SPURS_QUEUES) {
        /* A previous cellSpursFinalize may have cancelled this queue. Attaching
         * gives it a producer again, so lift that -- otherwise a title that
         * tears its audio down and brings it back finds every receive failing. */
        sys_event_queue_uncancel_by_id(queue);
        int dup = 0;
        for (int i = 0; i < s_spurs_event_queue_n; i++)
            if (s_spurs_event_queue[i] == queue) dup = 1;
        if (!dup) { s_spurs_event_queue_owner[s_spurs_event_queue_n] = (u32)(uintptr_t)spurs;
                    s_spurs_event_queue[s_spurs_event_queue_n++] = queue; }
    }

    u8* port_h = GUEST_PTR(port, u8*);

    /* Static: the caller names the port in *port. Dynamic: pick a free one,
     * 0x10..0x3F first (the low ports are the ones titles ask for by number),
     * and hand it back. This used to write 0 either way, so every attach
     * landed on port 0 and the SPU's real port number routed nowhere. */
    u32 p = *port_h;
    if (isDynamic) {
        p = 64;
        for (u32 i = 0x10; i < 64 && p == 64; i++) if (!s_spurs_port_queue[i]) p = i;
        for (u32 i = 0; i < 0x10 && p == 64; i++) if (!s_spurs_port_queue[i]) p = i;
        if (p == 64) { ReleaseSRWLockExclusive(&s_spurs_queue_lock); return CELL_SPURS_CORE_ERROR_BUSY; }
        *port_h = (u8)p;
    } else if (p >= 64) {
        ReleaseSRWLockExclusive(&s_spurs_queue_lock);
        return CELL_SPURS_CORE_ERROR_INVAL;
    } else if (s_spurs_port_queue[p]) {
        ReleaseSRWLockExclusive(&s_spurs_queue_lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    s_spurs_port_queue[p] = queue;
    printf("[cellSpurs] AttachLv2EventQueue(queue=%u) port=%u%s\n", queue, p,
           isDynamic ? " (dynamic)" : "");
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
    return CELL_OK;
}

s32 cellSpursDetachLv2EventQueue(CellSpurs* spurs, u8 port)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    if (port < 64) s_spurs_port_queue[port] = 0;
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
    printf("[cellSpurs] DetachLv2EventQueue(port=%u)\n", port);
    return CELL_OK;
}

/* Validate guest backing before forming a host pointer. A zero VM size is
 * the existing full-address-space convention; mapped native-VA ports can
 * use a null base with a nonzero VM size. */
static int spurs_guest_range_valid(u32 ea, u32 bytes)
{
    extern u32 ppu_vm_size;
    u64 end = (u64)ea + bytes;
    uintptr_t base = (uintptr_t)vm_base;
    return bytes && (vm_base || ppu_vm_size) && end <= 0x100000000ull &&
           (!ppu_vm_size || end <= ppu_vm_size) && base <= UINTPTR_MAX - ea &&
           base + ea <= UINTPTR_MAX - (bytes - 1u);
}

/* =========================================================================
 * Taskset
 * =====================================================================*/

/* A taskset is a workload of its instance, with the taskset as its argument
 * (spurs_sleeper_taskset). The runtime starts tasks itself, so the entry is not
 * enabled and the scheduler passes over it; no policy module marks it here.
 * Ids are taken from the top, so cellSpursAddWorkload returns the ones it
 * always has. With none free the taskset goes without, as id 0. */
static void spurs_taskset_drop_wid(u32 taskset_ea)
{
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    for (u32 i = 0; i < SPURS_MAX_WID; i++)
        if (s_workloads[i].in_use && !s_workloads[i].pm && s_workloads[i].data == taskset_ea)
            memset(&s_workloads[i], 0, sizeof(s_workloads[i]));
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
}
static u32 spurs_taskset_take_wid(u32 spurs_ea, u32 taskset_ea)
{
    spurs_taskset_drop_wid(taskset_ea);   /* created again without a join */
    struct SpursInst* si;
    if (spurs_api_lock(spurs_ea, &si)) return 0;
    u32 wid = si->is2 ? SPURS_MAX_WID : 16u;
    while (wid && s_workloads[wid - 1].in_use) wid--;
    if (wid--) {
        s_workloads[wid].in_use = 1;
        s_workloads[wid].data = taskset_ea;
        s_workloads[wid].spurs_ea = spurs_ea;
        for (u32 o = 0; o < SPURS_WKL_INFO_SZ; o += 8)
            vm_write64(spurs_ea + wkl_info_off(wid) + o, o == 8 ? taskset_ea : 0);
    } else {
        fprintf(stderr, "[cellSpurs] no workload id left for taskset 0x%08X\n", taskset_ea);
        wid = 0;
    }
    spurs_api_unlock(si);
    return wid;
}

static s32 spurs_create_taskset(CellSpurs* spurs, CellSpursTaskset* taskset,
                                u64 args, const u8* priority, u32 maxContention,
                                u32 taskset_size)
{
    (void)args; (void)priority; (void)maxContention;

    /* Capture the GUEST EAs (raw register values) BEFORE host translation -- the real
     * BE taskset builder writes to guest memory at these EAs. */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    uint32_t spurs_ea   = (uint32_t)(uintptr_t)spurs;

    /* Args arrive as guest effective addresses (ps3_hle_call passes raw guest
     * register values); translate to host before dereferencing. */
    if (!spurs_ea || !taskset_ea) {
        fprintf(stderr, "[cellSpurs] CreateTaskset REJECT null (spurs=0x%08X taskset=0x%08X)\n",
                spurs_ea, taskset_ea);
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    }

    if (!spurs_inst_find(spurs_ea)) {
        fprintf(stderr, "[cellSpurs] CreateTaskset REJECT unregistered spurs=0x%08X (taskset=0x%08X)\n",
                spurs_ea, taskset_ea);
        return CELL_SPURS_CORE_ERROR_STAT;
    }

    if (!spurs_guest_range_valid(taskset_ea, taskset_size))
        return (s32)0x8041090Du; /* host backing safety, before writes */
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    memset(taskset, 0, taskset_size);

    /* Write the REAL big-endian CellSpursTaskset layout (fork Option-B) so the lifted
     * SPU leaf + spurs_pm_build_context read valid data (the native writes above are
     * little-endian = garbage to the SPU). Overwrites 0x00-0x80 with BE fields. */
    spurs_taskset_init(taskset_ea, spurs_ea, args, spurs_taskset_take_wid(spurs_ea, taskset_ea),
                       taskset_size, /*evf1*/0, /*evf2*/0);
    g_ydkj_real_taskset_ea = taskset_ea;

    g_ydkj_real_spurs_ea = spurs_ea;   /* capture for the taskset-policy handoff (LS[0x1C0]) */
    /* Known to the runtime from now on, so tasks an SPU creates in it start
     * (spu_taskset_line_committed). */
    extern void spu_taskset_register(uint32_t ea);
    spu_taskset_register(taskset_ea);
    printf("[cellSpurs] CreateTaskset() ea=0x%08X spurs=0x%08X (real BE layout)\n", taskset_ea, spurs_ea);
    return CELL_OK;
}

s32 cellSpursCreateTaskset(CellSpurs* spurs, CellSpursTaskset* taskset,
                           u64 args, const u8* priority, u32 maxContention)
{
    return spurs_create_taskset(spurs, taskset, args, priority, maxContention,
                                CSTS_STRUCT_END);
}

s32 cellSpursCreateTasksetWithAttribute(CellSpurs* spurs,
                                        CellSpursTaskset* taskset,
                                        const CellSpursTasksetAttribute* attr)
{
    u32 attr_ea = (u32)(uintptr_t)attr;
    if (!attr_ea) return (s32)0x80410911u;
    if (attr_ea & 7u) return (s32)0x80410910u;
    if (!spurs_guest_range_valid(attr_ea, sizeof(*attr))) return (s32)0x8041090Du;
    const CellSpursTasksetAttribute* attr_h = GUEST_PTR(attr, const CellSpursTasksetAttribute*);
    u32 size = attr_h->tasksetSize;
    if (size != 0x1900u && size != 0x2900u) return (s32)0x80410902u;
    return spurs_create_taskset(spurs, taskset, attr_h->args, NULL, 0, size);
}

static int task2_range_valid(u64 ea, u32 bytes)
{
    return ea <= UINT32_MAX && spurs_guest_range_valid((u32)ea, bytes);
}

/* CellSpursTasksetAttribute2 (512 bytes, big-endian in guest memory):
 * +0x00 revision u32, +0x04 name char*, +0x08 args u64, +0x10 priority u8[8],
 * +0x18 maxContention u32, +0x1C enableClearLs s32, +0x20 taskNameBuffer. */
enum {
#if defined(PS3RECOMP_SPURS_TASK2) && PS3RECOMP_SPURS_TASK2
    TS2ATTR_SIZE        = 0x200,
#else
    TS2ATTR_SIZE        = 0x80,
#endif
    TS2ATTR_REVISION    = 0x00,
    TS2ATTR_ARGS        = 0x08,
    TS2ATTR_PRIORITY    = 0x10,
    TS2ATTR_MAX_CONT    = 0x18,
    TS2ATTR_NAME_BUF    = 0x20,
    SPURS_TASKSET2_SIZE = 0x2900,   /* CellSpursTaskset2 */
};

s32 _cellSpursTasksetAttribute2Initialize(u64 attr_ea, u32 revision)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!task2_range_valid(attr_ea, TS2ATTR_SIZE)) return (s32)0x8041090Du;
    memset(vm_base + (u32)attr_ea, 0, TS2ATTR_SIZE);
    vm_write32((u32)attr_ea + TS2ATTR_REVISION, revision);
    memset(vm_base + (u32)attr_ea + TS2ATTR_PRIORITY, 1, 8);
    vm_write32((u32)attr_ea + TS2ATTR_MAX_CONT, 8);
    return CELL_OK;
}

/* (spurs, CellSpursTaskset2* taskset, const CellSpursTasksetAttribute2* attr);
 * a null attr means the defaults above. */
s32 cellSpursCreateTaskset2(CellSpurs* spurs, CellSpursTaskset* taskset, u64 attr_ea)
{
#if defined(PS3RECOMP_SPURS_TASK2) && PS3RECOMP_SPURS_TASK2
    u64 owner = (uintptr_t)spurs, ea = (uintptr_t)taskset;
    if (!owner || !ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if ((owner | ea) & 127u) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (owner > UINT32_MAX || !task2_range_valid(ea, SPURS_TASKSET2_SIZE) ||
        (attr_ea && !task2_range_valid(attr_ea, TS2ATTR_SIZE)))
        return CELL_SPURS_TASK_ERROR_FAULT;
    if (!spurs_inst_find((u32)owner)) return CELL_SPURS_TASK_ERROR_STAT;
    u32 names = attr_ea ? vm_read32((u32)attr_ea + TS2ATTR_NAME_BUF) : 0;
    if (names & 15u) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (names && !task2_range_valid(names, 4096)) return CELL_SPURS_TASK_ERROR_FAULT;
    u32 max = attr_ea ? vm_read32((u32)attr_ea + TS2ATTR_MAX_CONT) : 8;
    if (!max || max > 8) return CELL_SPURS_TASK_ERROR_INVAL;
    if (attr_ea) for (unsigned i = 0; i < 8; ++i)
        if (vm_read8((u32)attr_ea + TS2ATTR_PRIORITY + i) > 15) return CELL_SPURS_TASK_ERROR_INVAL;
    u64 args = attr_ea ? vm_read64((u32)attr_ea + TS2ATTR_ARGS) : 0;
    spu_taskset2_lock();
    if (spu_taskset2_known((u32)ea)) { spu_taskset2_unlock(); return CELL_SPURS_TASK_ERROR_BUSY; }
    extern int64_t sys_event_flag_set_host(uint32_t, uint64_t);
    uint8_t* saved = malloc(SPURS_TASKSET2_SIZE);
    if (!saved || !spu_taskset2_register_notify((u32)ea, sys_event_flag_set_host)) {
        free(saved); spu_taskset2_unlock(); return CELL_SPURS_TASK_ERROR_NOMEM;
    }
    memcpy(saved, vm_base + (u32)ea, SPURS_TASKSET2_SIZE);
    memset(vm_base + (u32)ea, 0, SPURS_TASKSET2_SIZE);
    spurs_taskset_init((u32)ea, (u32)owner, args, 0, SPURS_TASKSET2_SIZE, 0, 0);
    extern int64_t sys_event_flag_create_host(uint32_t, uint64_t);
    extern int64_t sys_event_flag_destroy_host(uint32_t);
    int64_t rc = sys_event_flag_create_host((u32)ea + CSTS_EVENT_FLAG_ID1, 0);
    if (!rc) rc = sys_event_flag_create_host((u32)ea + CSTS_EVENT_FLAG_ID2, 0);
    if (rc) {
        u32 id = vm_read32((u32)ea + CSTS_EVENT_FLAG_ID1);
        if (id) sys_event_flag_destroy_host(id);
        memcpy(vm_base + (u32)ea, saved, SPURS_TASKSET2_SIZE);
        spu_taskset2_release((u32)ea);
    } else {
        vm_write8((u32)ea + CSTS_ENABLE_CLEAR_LS,
                  attr_ea && vm_read32((u32)attr_ea + 0x1c) ? 1 : 0);
        vm_write64((u32)ea + 0x18a8, names);
        if (names) memset(vm_base + names, 0, 4096);
    }
    free(saved); spu_taskset2_unlock();
    return rc ? CELL_SPURS_TASK_ERROR_AGAIN : CELL_OK;
#else
    u64 args = 0;
    u32 maxContention = 8;
    if (attr_ea) {
        if (!spurs_guest_range_valid((u32)attr_ea, TS2ATTR_SIZE)) return (s32)0x8041090Du;
        args = vm_read64((u32)attr_ea + TS2ATTR_ARGS);
        maxContention = vm_read32((u32)attr_ea + TS2ATTR_MAX_CONT);
        if (vm_read32((u32)attr_ea + TS2ATTR_NAME_BUF) & 0xFu) return CELL_SPURS_TASK_ERROR_ALIGN;
    }
    if (((u32)(uintptr_t)taskset) & 0x7Fu) return CELL_SPURS_TASK_ERROR_ALIGN;
    s32 rc = spurs_create_taskset(spurs, taskset, args, NULL, maxContention, SPURS_TASKSET2_SIZE);
    if (rc == CELL_OK) {
        u32 ts_ea = (u32)(uintptr_t)taskset;
        /* Only a Taskset2 has the task exit-code array (+0x1980) that the SPU
         * side of cellSpursJoinTask2 reads; the runtime fills it on task exit
         * for the tasksets registered here. */
        spu_taskset2_register(ts_ea);
        /* A Taskset2 also carries two lv2 event flags (ids at +0x1898 and
         * +0x189C), and the SPU task library refuses to create a task in a
         * taskset whose flags are 0 (CELL_SPURS_TASK_ERROR_PERM). God of War:
         * Ascension's tasks start their next phase that way, from the SPU. */
        extern int64_t sys_event_flag_create_host(uint32_t id_out, uint64_t init_pattern);
        sys_event_flag_create_host(ts_ea + CSTS_EVENT_FLAG_ID1, 0);
        sys_event_flag_create_host(ts_ea + CSTS_EVENT_FLAG_ID2, 0);
    }
    return rc;
#endif
}

s32 cellSpursDestroyTaskset(CellSpursTaskset* taskset)
{
    if (!taskset)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    spurs_taskset_drop_wid((u32)(uintptr_t)taskset);

    printf("[cellSpurs] DestroyTaskset()\n");
    return CELL_OK;
}

s32 cellSpursShutdownTaskset(CellSpursTaskset* taskset)
{
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    if (!taskset)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    printf("[cellSpurs] ShutdownTaskset()\n");
    return CELL_OK;
}

s32 cellSpursJoinTaskset(CellSpursTaskset* taskset)
{
    if (!taskset)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    spurs_taskset_drop_wid((u32)(uintptr_t)taskset);

    printf("[cellSpurs] JoinTaskset()\n");
    /* In a full implementation, wait for all tasks to complete */
    return CELL_OK;
}

s32 cellSpursTasksetAttributeInitialize(CellSpursTasksetAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    memset(attr, 0, sizeof(CellSpursTasksetAttribute));
    attr->revision = 1;
    attr->tasksetSize = CSTS_STRUCT_END;
    return CELL_OK;
}

s32 cellSpursTasksetAttributeSetName(CellSpursTasksetAttribute* attr,
                                      const char* name)
{
    (void)name;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    return CELL_OK;
}

/* Task2 ABI, lifecycle evidence and host error mapping: docs/spurs-task2.md. */
enum {
    TS2_EXITCODE = 0x1980,
    TS2_EXITCODE_STRIDE = 16,
    TS2_STRUCT_END = 0x2900,
};


/* Shared validated transaction for the BinInfo and Attribute2 APIs. */
static s32 task2_create(u64 taskset_ea, u64 taskId_ea, u64 elf,
                       u64 argument_ea, u64 context_ea, u32 size_context,
                       u64 pattern_ea, u64 name_ea)
{
    if (!taskset_ea || !taskId_ea || !elf) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if ((taskset_ea & 127u) || (elf & 15u) || (context_ea & 127u)) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (context_ea && size_context < 1024) return CELL_SPURS_TASK_ERROR_INVAL;
    if (!task2_range_valid(taskset_ea, TS2_STRUCT_END) ||
        !task2_range_valid(taskId_ea, 4) || !task2_range_valid(elf, 52) ||
        (argument_ea && !task2_range_valid(argument_ea, 16)) ||
        (pattern_ea && !task2_range_valid(pattern_ea, 16)) ||
        (context_ea && !task2_range_valid(context_ea, size_context))) return CELL_SPURS_TASK_ERROR_FAULT;
    u32 args[4] = {0}, pattern[4] = {0};
    u32 blocks = context_ea ? (size_context > 0x3d400 ? 122 : (size_context-1024)/2048) : 0;
    unsigned bits = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (argument_ea) args[i] = vm_read32((u32)argument_ea + 4*i);
        if (context_ea && pattern_ea) pattern[i] = vm_read32((u32)pattern_ea + 4*i);
        for (u32 word = pattern[i]; word; word &= word-1) ++bits;
    }
    if (bits > blocks || (pattern[0] & 0xfc000000u)) return CELL_SPURS_TASK_ERROR_INVAL;
    extern u32 ppu_vm_size;
    u64 available = (ppu_vm_size ? (u64)ppu_vm_size : 0x100000000ull) - elf;
    if (available > 2u*1024*1024) available = 2u*1024*1024;
    const uint8_t* image = vm_base + (u32)elf;
    size_t size = spu_task2_image_size(image, (size_t)available);
    if (!size) return CELL_SPURS_TASK_ERROR_NOEXEC;
    spu_taskset2_lock();
    u32 ea = (u32)taskset_ea;
    s32 rc = CELL_OK;
    if (!spu_taskset2_known(ea) || vm_read32(ea+CSTS_SIZE_FIELD) < TS2_STRUCT_END ||
        (!vm_read32(ea+CSTS_EVENT_FLAG_ID1) && !vm_read32(ea+CSTS_EVENT_FLAG_ID2)))
        rc = CELL_SPURS_TASK_ERROR_PERM;
    else if (vm_read8(ea+0x70) & 2) rc = CELL_SPURS_TASK_ERROR_BUSY;
    u64 names_ea = vm_read64(ea+0x18a8);
    if (!rc && names_ea && !task2_range_valid(names_ea, 4096)) rc=CELL_SPURS_TASK_ERROR_FAULT;
    u32 names = (u32)names_ea;
    char name[32] = {0};
    if (!rc && names && name_ea) {
        for (unsigned i=0; i<31; ++i) {
            if (!task2_range_valid(name_ea+i, 1)) { rc=CELL_SPURS_TASK_ERROR_FAULT; break; }
            name[i]=(char)vm_read8((u32)name_ea+i); if (!name[i]) break;
        }
    }
    if (rc) { spu_taskset2_unlock(); return rc; }
    u32 slot = spurs_taskset_take_slot(ea, 128);
    if (slot == 128) { spu_taskset2_unlock(); return CELL_SPURS_TASK_ERROR_AGAIN; }
    u32 ti = ea + CSTS_TASKINFO + slot*TI_SIZE, rec = ea + TS2_EXITCODE + slot*16;
    uint8_t old_info[TI_SIZE], old_exit[16], old_name[32];
    memcpy(old_info, vm_base+ti, TI_SIZE); memcpy(old_exit, vm_base+rec, 16);
    if (names) memcpy(old_name, vm_base+names+slot*32, 32);
    spurs_taskset_add_task(ea, slot, elf|4u, context_ea|blocks, args, pattern);
    spu_taskset2_set_exit(ea, slot, 0, 0);
    spu_lockline_lock();
    ++vm_base[ea+0x71]; spu_coh_notify_write(ea);
    spu_lockline_unlock();
    if (names && name_ea) memcpy(vm_base+names+slot*32, name, 32);
    int dispatch = spu_workload_dispatch_task2(image, (u32)size, (u32)context_ea, ea, slot);
    if (dispatch != 1) {
        rc = dispatch == -1 ? CELL_SPURS_TASK_ERROR_NOSYS : dispatch == -2 ?
             CELL_SPURS_TASK_ERROR_NOMEM : dispatch == -3 ? CELL_SPURS_TASK_ERROR_NOEXEC : CELL_SPURS_TASK_ERROR_AGAIN;
        spu_lockline_lock();
        for (unsigned off=0; off<=0x50; off+=0x10)
            vm_base[ea+off+slot/8] &= (uint8_t)~(0x80u >> (slot&7));
        memcpy(vm_base+ti, old_info, TI_SIZE); memcpy(vm_base+rec, old_exit, 16);
        --vm_base[ea+0x71];
        if (names) memcpy(vm_base+names+slot*32, old_name, 32);
        spu_coh_notify_write(ea); spu_coh_notify_write(rec);
        spu_lockline_unlock();
    } else vm_write32((u32)taskId_ea, slot);
    spu_taskset2_unlock(); return rc;
}

/* Firmware ABI: the seventh argument and BinInfo reserved word must be zero. */
s32 cellSpursCreateTask2WithBinInfo(u64 taskset_ea, u64 taskId_ea, u64 binInfo_ea,
                                    u64 argument_ea, u64 context_ea, u64 name_ea,
                                    u64 reserved)
{
#if defined(PS3RECOMP_SPURS_TASK2) && PS3RECOMP_SPURS_TASK2
    if (!binInfo_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (reserved) return CELL_SPURS_TASK_ERROR_INVAL;
    if (!task2_range_valid(binInfo_ea,32)) return CELL_SPURS_TASK_ERROR_FAULT;
    if (vm_read32((u32)binInfo_ea+12)) return CELL_SPURS_TASK_ERROR_INVAL;
    return task2_create(taskset_ea,taskId_ea,vm_read64((u32)binInfo_ea),argument_ea,
                        context_ea,vm_read32((u32)binInfo_ea+8),binInfo_ea+16,name_ea);
#else
    return CELL_SPURS_TASK_ERROR_NOSYS;
#endif
}

/* Scoped notification waiter. Lock order is Task2 lifetime -> guest lock-line
 * -> waiter mutex. Both outer locks are dropped before waiting. A notification
 * between checking the predicate and entering the wait is remembered. */
typedef struct {
#ifdef _WIN32
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t lock;
    pthread_cond_t cv;
#endif
    int notified;
} Task2Wait;

static void task2_written(void* opaque)
{
    Task2Wait* wait = (Task2Wait*)opaque;
#ifdef _WIN32
    EnterCriticalSection(&wait->lock);
    wait->notified = 1;
    WakeConditionVariable(&wait->cv);
    LeaveCriticalSection(&wait->lock);
#else
    pthread_mutex_lock(&wait->lock);
    wait->notified = 1;
    pthread_cond_signal(&wait->cv);
    pthread_mutex_unlock(&wait->lock);
#endif
}

s32 cellSpursJoinTask2(u64 taskset_ea, u32 taskId, u64 exitCode_ea)
{
#if defined(PS3RECOMP_SPURS_TASK2) && PS3RECOMP_SPURS_TASK2
    if (!taskset_ea || !exitCode_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (taskset_ea & 127u) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (taskId >= 128) return CELL_SPURS_TASK_ERROR_INVAL;
    if (!task2_range_valid(taskset_ea, TS2_STRUCT_END) || !task2_range_valid(exitCode_ea, 4))
        return CELL_SPURS_TASK_ERROR_FAULT;
    Task2Wait wait; wait.notified = 0;
#ifdef _WIN32
    InitializeCriticalSection(&wait.lock); InitializeConditionVariable(&wait.cv);
#else
    if (pthread_mutex_init(&wait.lock, NULL)) return CELL_SPURS_TASK_ERROR_NOMEM;
    if (pthread_cond_init(&wait.cv, NULL)) {
        pthread_mutex_destroy(&wait.lock); return CELL_SPURS_TASK_ERROR_NOMEM;
    }
#endif
    u32 ea=(u32)taskset_ea, rec=ea+TS2_EXITCODE+16*taskId, code=0;
    s32 rc=CELL_OK; int claimed=0;
    u32 event_flag=0;
    spu_coh_watch watch;
    spu_taskset2_lock(); spu_lockline_lock();
    spu_coh_watch_add(&watch, rec, task2_written, &wait);
    for (;;) {
        uint8_t* record=vm_base+rec;
        u32 state=record[15]&15;
        if (!spu_taskset2_known(ea)) { rc=CELL_SPURS_TASK_ERROR_STAT; break; }
        u64 names_ea=vm_read64(ea+0x18a8);
        if (names_ea && !task2_range_valid(names_ea,4096)) {
            if (claimed) { record[14]=0; memset(record,0,8); spu_coh_notify_write(rec); }
            rc=CELL_SPURS_TASK_ERROR_FAULT; break;
        }
        if (!claimed) {
            if (record[14] || (state!=2 && state!=3 && record[15]!=0x11)) {
                rc=CELL_SPURS_TASK_ERROR_STAT; break;
            }
            if (state==1 && (vm_read64(rec)!=0)) { rc=CELL_SPURS_TASK_ERROR_BUSY; break; }
            event_flag=vm_read32(ea+CSTS_EVENT_FLAG_ID1+(taskId/64)*4);
            record[0]=event_flag>>24; record[1]=event_flag>>16;
            record[2]=event_flag>>8; record[3]=event_flag;
            record[4]=record[5]=record[6]=0xff; record[7]=(uint8_t)taskId;
            record[14]=1; claimed=1; /* one consuming Join per task instance */
            spu_coh_notify_write(rec);
        }
        if ((state==2 || state==3) && !spu_taskset2_busy(ea, taskId)) {
            code=((u32)record[8]<<24)|((u32)record[9]<<16)|((u32)record[10]<<8)|record[11];
            rc = state==3 ? CELL_SPURS_TASK_ERROR_SHUTDOWN : CELL_OK;
            memset(record,0,16);
            for (unsigned off=0; off<=0x50; off+=0x10)
                vm_base[ea+off+taskId/8] &= (uint8_t)~(0x80u>>(taskId&7));
            if (vm_base[ea+0x71]) --vm_base[ea+0x71];
            u32 names=(u32)vm_read64(ea+0x18a8);
            if (names) vm_base[names+32*taskId]=0;
            spu_coh_notify_write(ea); spu_coh_notify_write(rec);
            break;
        }
        spu_lockline_unlock(); spu_taskset2_unlock();
#ifdef _WIN32
        EnterCriticalSection(&wait.lock);
        while (!wait.notified) if (!SleepConditionVariableCS(&wait.cv,&wait.lock,INFINITE)) abort();
        wait.notified=0; LeaveCriticalSection(&wait.lock);
#else
        pthread_mutex_lock(&wait.lock);
        while (!wait.notified) if (pthread_cond_wait(&wait.cv,&wait.lock)) abort();
        wait.notified=0; pthread_mutex_unlock(&wait.lock);
#endif
        spu_taskset2_lock(); spu_lockline_lock();
    }
    spu_coh_watch_remove(&watch);
    spu_lockline_unlock();
    /* Publish while lifetime is still held: Destroy cannot complete before
     * this caller's last access, even if output aliases the taskset. */
    if (claimed && event_flag && (rc==CELL_OK || (u32)rc==CELL_SPURS_TASK_ERROR_SHUTDOWN)) {
        extern int64_t sys_event_flag_clear_host(uint32_t, uint64_t);
        sys_event_flag_clear_host(event_flag, ~(1ull << (taskId&63)));
    }
    if (rc==CELL_OK) vm_write32((u32)exitCode_ea,code);
    spu_taskset2_unlock();
#ifdef _WIN32
    DeleteCriticalSection(&wait.lock);
#else
    pthread_cond_destroy(&wait.cv); pthread_mutex_destroy(&wait.lock);
#endif
    return rc;
#else
    return CELL_OK;   /* what titles got while this was an unresolved import */
#endif
}

s32 cellSpursDestroyTaskset2(u64 taskset_ea)
{
#if defined(PS3RECOMP_SPURS_TASK2) && PS3RECOMP_SPURS_TASK2
    if (!taskset_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (taskset_ea&127u) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (!task2_range_valid(taskset_ea,TS2_STRUCT_END)) return CELL_SPURS_TASK_ERROR_FAULT;
    u32 ea=(u32)taskset_ea;
    spu_taskset2_lock();
    s32 rc=CELL_OK;
    if (vm_read32(ea+CSTS_WID)>31) rc=CELL_SPURS_TASK_ERROR_INVAL;
    else if (!spu_taskset2_known(ea)) rc=CELL_SPURS_TASK_ERROR_STAT;
    else if (spu_taskset2_busy(ea,128)) rc=CELL_SPURS_TASK_ERROR_BUSY;
    spu_lockline_lock();
    if (!rc) {
        if (vm_base[ea+0x70]&2) rc=CELL_SPURS_TASK_ERROR_INVAL;
        else if (vm_base[ea+0x71]) rc=CELL_SPURS_TASK_ERROR_BUSY;
        for (unsigned i=0; i<16 && !rc; ++i)
            if (vm_base[ea+CSTS_ENABLED+i]) rc=CELL_SPURS_TASK_ERROR_BUSY;
        for (unsigned i=0; i<128 && !rc; ++i)
            if (vm_base[ea+TS2_EXITCODE+16*i+14]) rc=CELL_SPURS_TASK_ERROR_BUSY;
        if (!rc) { vm_base[ea+0x70]|=2; spu_coh_notify_write(ea); }
    }
    spu_lockline_unlock();
    if (!rc) {
        extern int64_t sys_event_flag_destroy_host(uint32_t);
        for (unsigned off=CSTS_EVENT_FLAG_ID1; off<=CSTS_EVENT_FLAG_ID2; off+=4) {
            u32 id=vm_read32(ea+off);
            if (id) sys_event_flag_destroy_host(id);
            vm_write32(ea+off,0);
        }
        spu_taskset2_release(ea);
        vm_write32(ea+CSTS_WID,32);
    }
    spu_taskset2_unlock(); return rc;
#else
    return CELL_OK;   /* what titles got while this was an unresolved import */
#endif
}

/* =========================================================================
 * Task
 * =====================================================================*/

/* Real SDK ABI (verified against RPCS3 cellSpurs.cpp:370):
 *   cellSpursCreateTask(taskset, taskId, elf, context, sizeContext,
 *                       CellSpursTaskLsPattern* lsPattern,
 *                       CellSpursTaskArgument*  argument)
 * -- SEVEN args (r3..r9), not six. The old 6-arg form treated r8 as an opaque
 * `attr` and never read r9 (the argument), so the task's 16-byte work-descriptor
 * argument was dropped and TaskInfo.args stayed 0. LBP's audio task DMAs its work
 * from an EA computed out of r3 = that argument (spu_0003 task main @0x17e70:
 * `wrch $ch18, f(r3.word3)`), so a zero argument makes it GET from EA 0 and
 * stall. lsPattern/argument arrive as guest EAs (generic adapter forwards r3..r10). */
s32 cellSpursCreateTask(CellSpursTaskset* taskset, CellSpursTaskId* taskId,
                        void* elf, void* context, u32 sizeContext,
                        u32 lsPattern_ea, u32 argument_ea)
{
    (void)context; (void)sizeContext;

    /* Read the 16-byte CellSpursTaskArgument + optional LS pattern from guest mem. */
    uint32_t task_arg[4] = {0,0,0,0};
    uint32_t task_lsp[4] = {0,0,0,0};
    if (argument_ea)  for (int _i=0;_i<4;_i++) task_arg[_i] = vm_read32(argument_ea + _i*4);
    if (lsPattern_ea) for (int _i=0;_i<4;_i++) task_lsp[_i] = vm_read32(lsPattern_ea + _i*4);

    /* Capture guest EAs BEFORE host translation (the real BE taskset builder + the
     * SPU DMA use guest EAs). */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    uint32_t elf_ea     = (uint32_t)(uintptr_t)elf;
    uint32_t context_ea = (uint32_t)(uintptr_t)context;

    /* taskId/taskset are guest EAs; translate before deref. elf/context stay
     * guest EAs (handled below — elf is translated for load, context kept EA). */
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    CellSpursTaskId* taskId_h = GUEST_PTR(taskId, CellSpursTaskId*);

    if (!taskset) {
        fprintf(stderr, "[cellSpurs] CreateTask REJECT null taskset (elf=0x%08X)\n", elf_ea);
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    }

    if (!spu_taskset2_known(taskset_ea) && !g_ydkj_real_taskset_ea) {
        /* Taskset2 construction deliberately does not seed legacy globals. */
        fprintf(stderr, "[cellSpurs] CreateTask REJECT no-init (taskset=0x%08X elf=0x%08X)\n",
                taskset_ea, elf_ea);
        return CELL_SPURS_TASK_ERROR_STAT;
    }

    /* Find a free task slot IN THIS TASKSET: the first task id whose bit in the
     * taskset's enabled bitset (+0x30, 128 bits, task 0 = MSB) is clear. Task
     * exit clears that bit (spu_taskset_task_exited), so ids recycle the way
     * real SPURS recycles them. The old scan of the global s_tasks[] never
     * freed a slot unless the task was joined; Havok creates a task per step
     * and never joins, so after 128 steps CreateTask failed and the physics
     * step waited forever for a task that was never started.
     * ponytail: s_tasks[] is shared by every taskset and now only records the
     * last task per slot id -- enough for JoinTask2's lookup; key it by
     * (taskset, id) if a title joins tasks in two tasksets at once. */
    /* The search and the enabled bit are one atomic step: a task exiting between
     * a plain read and the later bit set got its enabled bit back with no task
     * behind it, so cellSpursJoinTask2 on that id never returned. */
    u32 free_slot = spurs_taskset_take_slot(taskset_ea, CELL_SPURS_MAX_TASK);
    if (free_slot < CELL_SPURS_MAX_TASK) {
        u32 i = free_slot;
        {
            s_tasks[i].in_use = 1;
            s_tasks[i].id = s_next_task_id++;
            s_tasks[i].active = 1;
            s_tasks[i].completed = 0;
            s_tasks[i].exitCode = 0;
            s_tasks[i].entryPoint = elf;

            /* The guest reads this out-param BIG-ENDIAN, and a native store
             * put it in host order: task 1 came back to the game as 0x01000000,
             * which it then handed to _cellSpursSendSignal. No task by that id
             * exists, the signal was dropped, and the SPU task sat in
             * WAIT_SIGNAL while the PPU waited on the event flag it would have
             * set -- a two-sided deadlock from one missing byte swap.
             *
             * Hand back the SLOT INDEX, not the global counter: `i` is what
             * spurs_taskset_add_task() sets as the taskset's bitset bit and
             * what spu_taskset_signal_task() looks up, so the id the guest
             * signals with has to be the same number. */
            if (taskId) vm_write32((u32)(uintptr_t)taskId, i);
            (void)taskId_h;

            /* Register the task in the REAL BE taskset: writes task_info[slot]
             * (args/elf/context/ls_pattern) + sets enabled+ready bits so the PM's
             * SELECT_TASK picks it. Slot index i = the SPURS taskId (bitset bit). */
            { extern void spu_taskset_mark_running(uint32_t, uint32_t);
              spu_taskset_mark_running(taskset_ea, i); }
            { extern void spu_taskset2_set_exit(uint32_t, uint32_t, int, uint32_t);
              spu_taskset2_set_exit(taskset_ea, i, 0, 0); }   /* fresh entry for a recycled id */
            spurs_taskset_add_task(taskset_ea, i, (uint64_t)elf_ea,
                                   (uint64_t)context_ea, task_arg, task_lsp);
            /* Bridge to the image-22 dispatch so build_context uses this taskset+task. */
            g_ydkj_real_taskset_ea = taskset_ea;
            g_ydkj_real_taskid     = i;

            printf("[cellSpurs] CreateTask(id=%u, entry=%p, arg=%08X %08X %08X %08X"
                   " ctx=0x%08X lsp=%08X %08X %08X %08X)\n",
                   s_tasks[i].id, elf, task_arg[0], task_arg[1], task_arg[2], task_arg[3],
                   context_ea, task_lsp[0], task_lsp[1], task_lsp[2], task_lsp[3]);

            /* One-shot: dump the memory the task argument points at, to find the
             * pointer that reads back 0 (the task GETs from EA 0 -> some field of
             * its work descriptor is null in our run). Each of the 4 arg words that
             * looks like a valid guest EA gets 64 bytes dumped as BE u32s. */
            if (getenv("SPURS_TASKSET_TRACE")) {
                for (int a = 0; a < 4; a++) {
                    uint32_t p = task_arg[a];
                    if (p < 0x10000 || p >= 0x50000000u) continue;   /* not a plausible EA */
                    fprintf(stderr, "[argdump] arg[%d]=0x%08X ->", a, p);
                    for (int o = 0; o < 64; o += 4)
                        fprintf(stderr, " %08X", vm_read32(p + o));
                    fprintf(stderr, "\n");
                }
                /* Full heap object (arg[2], the audio engine object): the count the
                 * PPU validated is at +0xC8 (16-aligned, <=0x160 = stream count); the
                 * task's per-stream buffer pointers live at +0x124 (=arg[1]). Dump
                 * +0x00..+0x160 so we can see: 0 streams (task should yield) vs N
                 * streams with null data buffers (fill gap). */
                uint32_t ho = task_arg[2];
                if (ho >= 0x10000 && ho < 0x50000000u) {
                    fprintf(stderr, "[heapobj] 0x%08X count@+0xC8=0x%08X\n", ho, vm_read32(ho + 0xC8));
                    for (int o = 0; o < 0x160; o += 16)
                        fprintf(stderr, "  +%03X: %08X %08X %08X %08X\n", o,
                                vm_read32(ho+o), vm_read32(ho+o+4), vm_read32(ho+o+8), vm_read32(ho+o+12));
                }
                /* The descriptor block the SPU task actually DMAs + reads its buffer
                 * pointers from: v10[336..] at v10+1344 = arg[3]-64 (arg[3]=v10+1408).
                 * v10[344]=a1[141], v10[345]=a1[140] (the FMOD DSP buffers). If those
                 * words are 0 here, they are the null source (task GETs from EA 0). */
                uint32_t d = task_arg[3];
                if (d >= 0x10040 && d < 0x50000000u) {
                    uint32_t db = d - 64;   /* 0x0094F6C0 = v10+1344 */
                    fprintf(stderr, "[descblk] v10+1344=0x%08X (a1[141]@+0x20, a1[140]@+0x24):\n", db);
                    for (int o = 0; o < 0x40; o += 16)
                        fprintf(stderr, "  +%02X: %08X %08X %08X %08X\n", o,
                                vm_read32(db+o), vm_read32(db+o+4), vm_read32(db+o+8), vm_read32(db+o+12));
                }
                /* a1 (the FMOD object) = taskId_ea - 628 (sub_48420C passes the taskId
                 * out-param as (_DWORD)a1+628 for task 0). a1[140]/a1[141] (= a1+0x230/
                 * +0x234) are the null DSP-buffer fields. Log the EAs so the next run
                 * can YDKJ_WWATCH=<a1+0x230> to catch who should write it (or prove no
                 * one does). Only for task 0 (offset 628); task 1 uses +688. */
                uint32_t a1 = (uint32_t)(uintptr_t)taskId - 628u;
                if (a1 < 0x50000000u)
                    fprintf(stderr, "[a1obj] a1=0x%08X  a1+0x230(dsp0)=0x%08X val=0x%08X  "
                            "a1+0x234(dsp1)=0x%08X val=0x%08X\n", a1,
                            a1+0x230, vm_read32(a1+0x230), a1+0x234, vm_read32(a1+0x234));
                fflush(stderr);
            }

            /* Run the task's SPU program if a lifted build is registered for it.
             * The registry maps the task ELF (by content fingerprint) to its
             * pre-lifted native entry; dispatch loads the ELF into a local store
             * and runs it with the task arg in r3. INERT until the title
             * registers its lifted SPU set: an unregistered image MISSes and
             * returns 0, preserving the prior "track only" behaviour.
             *
             * NOTE: dispatch is synchronous (runs to completion inline). That
             * suits create+join task patterns; a workload/taskset whose SPU job
             * waits on concurrent PPU-side signals will want the async lv2
             * SPU-thread path instead — wired when a title exercises it. */
            if (elf) {
                /* elf/context are guest effective addresses; translate the image
                 * pointer to host memory for fingerprint+load, but keep context
                 * as the guest EA (the SPU job's DMA uses guest EAs / r3). */
                const uint8_t* host_elf = GUEST_PTR(elf, const uint8_t*);
                size_t sz = spu_elf_image_size(host_elf, 2u * 1024 * 1024);
                if (sz)
                    /* Async: SPURS tasks are persistent workers — running them
                     * inline would block this PPU thread forever (deadlock). */
                    spu_workload_dispatch_task(host_elf, (uint32_t)sz,
                                               (uint32_t)(uintptr_t)context, taskset_ea, i);
            }
            return CELL_OK;
        }
    }

    fprintf(stderr, "[cellSpurs] CreateTask: taskset 0x%08X has no free task id (all 128 enabled)\n",
            taskset_ea);
    return CELL_SPURS_TASK_ERROR_NOMEM;
}

/* The SDK's versioned task-attribute initializer. ABI (8 GPR args):
 *   r3=attr r4=revision r5=sdkVersion r6=eaElf r7=eaContext r8=sizeContext
 *   r9=lsPattern r10=argument
 * Stash the task ELF EA + context so cellSpursCreateTaskWithAttribute can
 * dispatch the SPU job. */
s32 _cellSpursTaskAttributeInitialize(CellSpursTaskAttribute* attr, u32 revision,
                                      u32 sdkVersion, u64 eaElf, u64 eaContext,
                                      u32 sizeContext, const void* lsPattern,
                                      const void* argument)
{
    (void)sdkVersion;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTaskAttribute*);
    memset(attr, 0, sizeof(CellSpursTaskAttribute));
    attr->revision    = revision;
    attr->sizeContext = sizeContext;
    attr->eaContext   = eaContext;
    attr->eaElf       = eaElf;
    /* lsPattern/argument are guest EAs of 16-byte blocks; carry them so
     * CreateTaskWithAttribute writes them into the TaskInfo. The SPU task
     * library refuses blocking waits for a task whose argument is zero or
     * whose lsPattern doesn't cover its stack (0x8041090F). */
    attr->lsPattern_ea = (u32)(uintptr_t)lsPattern;
    attr->argument_ea  = (u32)(uintptr_t)argument;

    /* SPURS_TASKATTR_R8: some callers use a SIX-argument form, passing only
     * r3..r8 -- r9/r10 then hold caller leftovers, not arguments. YDKJ is one:
     * func_00331DA4 sets r3..r8 and nothing else, so our 8-parameter prototype
     * reads lsPattern=r9 (a size, 0x0003D400) and argument=r10 (0x2E, the ASCII
     * terminator its hex-string parser stopped on). r8 is the real 16-byte
     * CellSpursTaskArgument -- proven by its contents matching the quadword the
     * SPU task later receives in r3. A zero/garbage argument makes the SPU task
     * library refuse every blocking wait (0x8041090F), which is exactly how the
     * CRI tasks end up parked in WAIT_SIGNAL forever.
     * CONFIRMED by a second, independently lifted title: Jackbox Party Pack
     * calls the same NID with the same shape -- r3=attr, r4=1, r5=0x00330000,
     * r6=eaElf, r7=sp+0x180, r8=sp+0x170 (two adjacent 16-byte blocks), and
     * r9/r10 never written. Two unrelated callers agreeing settles it, so this
     * is now the default; SPURS_TASKATTR_LEGACY=1 restores the old 8-arg read. */
    { static int s_r8 = -1;
      if (s_r8 < 0) s_r8 = getenv("SPURS_TASKATTR_LEGACY") ? 0 : 1;
      if (s_r8) {
          attr->argument_ea  = (u32)sizeContext;   /* r8 */
          attr->lsPattern_ea = 0;                  /* r9 was a leftover */
          printf("[cellSpurs] TaskAttr R8-form: argument_ea=0x%08X (was 0x%08X)\n",
                 attr->argument_ea, (u32)(uintptr_t)argument);
      } }
    /* SPURS_TASKATTR_DESC: a THIRD caller shape, found in Saints Row 2. Its
     * taskset builder (func_009F56E0) does not pass eaContext/sizeContext/
     * lsPattern as separate arguments at all -- r7 points at a 3-word
     * DESCRIPTOR it fills immediately before the call, and r8 is the argument:
     *
     *   009F58D0  addi r7, r1, 128     ; r7 = sp+0x80  -> the descriptor
     *   009F58D4  addi r8, r1, 176     ; r8 = sp+0xB0  -> CellSpursTaskArgument
     *   009F58E8  stw  r9,  0x80(r1)   ;   [0] context EA
     *   009F58EC  stw  r11, 0x84(r1)   ;   [1] context size, straight out of
     *                                  ;       cellSpursTaskGetContextSaveAreaSize
     *   009F58F0  stw  r25, 0x88(r1)   ;   [2] CellSpursTaskLsPattern*
     *
     * Read the 8-argument way, sizeContext comes out as r8 -- a STACK ADDRESS,
     * not a size (the log shows szctx=267382952 = 0x0FEFF0A8) -- and lsPattern
     * comes out of r9, which this caller never sets, so it is 0. Those are
     * exactly the conditions the SPU task library refuses to run a blocking
     * task under, and the tasks then park in WAIT_SIGNAL forever doing 0 ms of
     * work apiece, which is the symptom this title shows. Off by default: the
     * R8-form above is right for YDKJ and Jackbox and they are unaffected. */
    /* Auto-detect the descriptor form for the six-argument callers that pass
     * r8 = 0. MLB The Show 16's Bink task is one: r7 = a three-word descriptor
     * on the PPU stack, r8 = 0. The R8 branch above then leaves sizeContext
     * and lsPattern zero, which the SPU task library cannot run a blocking
     * wait with -- the Bink SPU task parks in WAIT_SIGNAL (live log:
     * `TaskAttr R8-form: argument_ea=0x00000000`, `szctx=0 lsp=0`) and no
     * movie ever decodes. Only r8 == 0 is treated as a candidate, so the
     * YDKJ/Jackbox R8 form (r8 = CellSpursTaskArgument*) is untouched; the
     * descriptor words are validated before use so a genuine zero-size
     * six-argument context is not misread. SPURS_TASKATTR_DESC forces the
     * old always-descriptor behaviour for other callers (Saints Row 2). */
    { static int s_desc = -1;
      if (s_desc < 0) s_desc = getenv("SPURS_TASKATTR_DESC") ? 1 : 0;
      int desc_auto = 0;
      if (!s_desc && sizeContext == 0 && eaContext != 0) {
          uint32_t d = (uint32_t)eaContext;          /* r7 */
          extern u32 ppu_vm_size;
          if (d >= 0x10000u && d < 0x30000000u &&
              (!ppu_vm_size || (uint64_t)d + 12 <= ppu_vm_size)) {
              /* Heap EAs here are 0x10..0x2F (e.g. 0x16xxxxxx), not < 0x10000000.
               * d[2] (lsPattern) is allowed to be 0: spurs_pm_build_context
               * installs a full-coverage pattern for every task anyway. */
              uint32_t c = vm_read32(d), sz = vm_read32(d + 4), lsp = vm_read32(d + 8);
              if (c >= 0x10000u && c < 0x30000000u && sz >= 0x100u && sz <= 0x100000u &&
                  (lsp == 0 || (lsp >= 0x10000u && lsp < 0x30000000u)))
                  desc_auto = 1;
          }
      }
      if (s_desc || desc_auto) {
          uint32_t d = (uint32_t)eaContext;          /* r7 */
          attr->eaContext    = vm_read32(d + 0);
          attr->sizeContext  = vm_read32(d + 4);
          attr->lsPattern_ea = vm_read32(d + 8);
          attr->argument_ea  = (u32)sizeContext;     /* r8 */
          printf("[cellSpurs] TaskAttr DESC-form%s: desc=0x%08X -> ctx=0x%08X size=%u lsp=0x%08X arg=0x%08X\n",
                 s_desc ? "" : " (auto)", d, (u32)attr->eaContext, attr->sizeContext,
                 attr->lsPattern_ea, attr->argument_ea);
      } }
    printf("[cellSpurs] _TaskAttributeInitialize(eaElf=0x%08X ctx=0x%08X szctx=%u lsp=0x%08X arg=0x%08X)\n",
           (u32)eaElf, (u32)attr->eaContext, attr->sizeContext,
           attr->lsPattern_ea, attr->argument_ea);
    return CELL_OK;
}

/* Create a task from a pre-initialized attribute (carries ELF EA + context).
 * Forwards to cellSpursCreateTask, which translates taskset/taskId and runs the
 * SPU image through spu_workload_dispatch. */
s32 cellSpursCreateTaskWithAttribute(CellSpursTaskset* taskset,
                                     CellSpursTaskId* taskId,
                                     CellSpursTaskAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    CellSpursTaskAttribute* attr_h = GUEST_PTR(attr, CellSpursTaskAttribute*);
    /* Dump the raw attribute: our struct doesn't model lsPattern/argument, and
     * a wait-capable task NEEDS its context size + ls pattern carried through
     * (a no-context task may not block -- SPU task-lib waits then fail with
     * ERROR_STAT). Learn the real field offsets from the bytes. */
    { uint32_t aea = (uint32_t)(uintptr_t)attr;
      static int _n = 0; if (PS3_LOG_FIRST(_n, 6)) {
        fprintf(stderr, "[cellSpurs] CreateTaskWithAttr attr=0x%08X raw:", aea);
        for (int o = 0; o < 0x40; o += 4) fprintf(stderr, " %08X", vm_read32(aea + o));
        fprintf(stderr, "\n"); } }
    /* taskset/taskId forwarded raw (callee translates); elf/context are guest
     * EAs, as are lsPattern/argument (stored by _cellSpursTaskAttributeInitialize;
     * dropping them left the TaskInfo with a zero argument + zero lsPattern and
     * the SPU task library then refuses every blocking wait with 0x8041090F --
     * LBP's binkspu movie-IO task spun forever on that). */
    return cellSpursCreateTask(taskset, taskId,
                               (void*)(uintptr_t)(u32)attr_h->eaElf,
                               (void*)(uintptr_t)(u32)attr_h->eaContext,
                               attr_h->sizeContext,
                               attr_h->lsPattern_ea, attr_h->argument_ea);
}

/* CellSpursTaskAttribute2 (256 bytes, big-endian in guest memory):
 * +0x00 revision u32, +0x04 sizeContext u32, +0x08 eaContext u64,
 * +0x10 lsPattern (16 bytes), +0x20 name char*. */
enum {
    TASK2ATTR_REVISION = 0x00,
    TASK2ATTR_SIZE_CTX = 0x04,
    TASK2ATTR_EA_CTX   = 0x08,
    TASK2ATTR_LS_PAT   = 0x10,
    TASK2ATTR_NAME     = 0x20,
};

s32 _cellSpursTaskAttribute2Initialize(u64 attr_ea, u32 revision)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!spurs_guest_range_valid((u32)attr_ea, 0x24)) return (s32)0x8041090Du;
    vm_write32((u32)attr_ea + TASK2ATTR_REVISION, revision);
    vm_write32((u32)attr_ea + TASK2ATTR_SIZE_CTX, 0);
    vm_write64((u32)attr_ea + TASK2ATTR_EA_CTX, 0);
    memset(vm_base + (u32)attr_ea + TASK2ATTR_LS_PAT, 0, 16);
    vm_write32((u32)attr_ea + TASK2ATTR_NAME, 0);
    return CELL_OK;
}

/* (CellSpursTaskset2* taskset, CellSpursTaskId* id, const void* elf,
 *  const CellSpursTaskArgument* argument, const CellSpursTaskAttribute2* attr)
 *
 * Creates and starts the task like cellSpursCreateTask, with the context and
 * LS pattern taken from the attribute. No signal goes with it: God of War:
 * Ascension's post-process tasks wait for one from the job that hands them a
 * frame, and a signal at creation made each run a batch from an empty control
 * block and write its label to EA 0. */
s32 cellSpursCreateTask2(CellSpursTaskset* taskset, u64 id_ea, u64 elf_ea,
                         u64 argument_ea, u64 attr_ea)
{
#if defined(PS3RECOMP_SPURS_TASK2) && PS3RECOMP_SPURS_TASK2
    if (!taskset || !id_ea || !elf_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    u64 context_ea=0, name_ea=0, pattern_ea=0;
    u32 size_context=0;
    if (attr_ea) {
        if (!task2_range_valid(attr_ea,0x24)) return CELL_SPURS_TASK_ERROR_FAULT;
        if (vm_read32((u32)attr_ea+TASK2ATTR_REVISION)) return CELL_SPURS_TASK_ERROR_INVAL;
        size_context=vm_read32((u32)attr_ea+TASK2ATTR_SIZE_CTX);
        context_ea=vm_read64((u32)attr_ea+TASK2ATTR_EA_CTX);
        pattern_ea=attr_ea+TASK2ATTR_LS_PAT;
        name_ea=vm_read32((u32)attr_ea+TASK2ATTR_NAME);
    }
    return task2_create((uintptr_t)taskset,id_ea,elf_ea,argument_ea,
                        context_ea,size_context,pattern_ea,name_ea);
#else
    if (!taskset || !id_ea || !elf_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    u32 context_ea = 0, size_context = 0, ls_pattern_ea = 0;
    if (attr_ea) {
        if (!spurs_guest_range_valid((u32)attr_ea, 0x24)) return (s32)0x8041090Du;
        size_context  = vm_read32((u32)attr_ea + TASK2ATTR_SIZE_CTX);
        context_ea    = (u32)vm_read64((u32)attr_ea + TASK2ATTR_EA_CTX);
        ls_pattern_ea = (u32)attr_ea + TASK2ATTR_LS_PAT;
    }
    s32 rc = cellSpursCreateTask(taskset, (CellSpursTaskId*)(uintptr_t)(u32)id_ea,
                                 (void*)(uintptr_t)(u32)elf_ea,
                                 (void*)(uintptr_t)context_ea, size_context,
                                 ls_pattern_ea, (u32)argument_ea);
    return rc;
#endif
}

/* The SDK's versioned taskset-attribute initializer. Only argTaskset and the
 * size are carried to creation: the taskset argument reaches every task in r4,
 * and a task that reads its setup through it (MLB The Show 16's Bink task DMAs
 * its event flag address from there) otherwise gets 0. */
s32 _cellSpursTasksetAttributeInitialize(CellSpursTasksetAttribute* attr,
                                         u32 revision, u32 sdkVersion, u64 argTaskset,
                                         u64 priority, u32 maxContention)
{
    (void)sdkVersion; (void)priority; (void)maxContention;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    memset(attr, 0, sizeof(CellSpursTasksetAttribute));
    attr->revision = revision ? revision : 1;
    attr->args = argTaskset;
    attr->tasksetSize = CSTS_STRUCT_END;
    printf("[cellSpurs] _TasksetAttributeInitialize(rev=%u)\n", revision);
    return CELL_OK;
}

s32 cellSpursJoinTask(CellSpursTaskset* taskset, CellSpursTaskId taskId,
                      s32* exitCode)
{
    (void)taskset;
    s32* exitCode_h = GUEST_PTR(exitCode, s32*);

    printf("[cellSpurs] JoinTask(id=%u)\n", taskId);

    /* Find the task and mark as completed */
    for (u32 i = 0; i < CELL_SPURS_MAX_TASK; i++) {
        if (s_tasks[i].in_use && s_tasks[i].id == taskId) {
            s_tasks[i].completed = 1;
            s_tasks[i].active = 0;
            if (exitCode_h)
                *exitCode_h = s_tasks[i].exitCode;
            s_tasks[i].in_use = 0;
            return CELL_OK;
        }
    }

    return CELL_SPURS_TASK_ERROR_SRCH;
}

s32 cellSpursSendSignal(CellSpursTaskset* taskset, CellSpursTaskId taskId)
{
    /* Capture the guest taskset EA before host translation -- the WAIT_SIGNAL
     * waiter (spu_taskset_wait_signal) keys on the guest EA + taskId. */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;

    printf("[cellSpurs] SendSignal(taskset=0x%08X id=%u)\n", taskset_ea, taskId);

    /* Deliver the signal for real: set the task's bit in the guest taskset's
     * SIGNALLED bitset and wake its blocked host thread. (Was a documented
     * no-op from the pre-SPU-execution era -- a dropped signal deadlocked any
     * task parked in WAIT_SIGNAL waiting for it.) */
    if (taskset_ea) spu_taskset_signal_task(taskset_ea, taskId);
    return CELL_OK;
}

s32 cellSpursTaskAttributeInitialize(CellSpursTaskAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTaskAttribute*);
    memset(attr, 0, sizeof(CellSpursTaskAttribute));
    attr->revision = 1;
    return CELL_OK;
}

/* NID: 0x34552FA6. Initialization only; task attachment and completion are
 * separate APIs. Use the firmware's task-domain errors here rather than the
 * legacy module-wide error aliases in cellSpurs.h. */
s32 cellSpursTaskExitCodeInitialize(CellSpursTaskExitCode* exitCode)
{
    u32 ea = (u32)(uintptr_t)exitCode;
    if (!ea) return (s32)0x80410911u;
    if (ea & 0x7Fu) return (s32)0x80410910u;

    /* A zero size denotes the existing fully backed 32-bit VM convention.
     * Native-VA ports may have a null base with a nonzero mapped size. Check
     * before forming a host address, so malformed EAs cannot wrap or write
     * outside a bounded arena. FAULT is a host-backing safety failure. */
    extern u32 ppu_vm_size;
    u64 end = (u64)ea + 0x80u;
    uintptr_t base = (uintptr_t)vm_base;
    if ((!vm_base && !ppu_vm_size) ||
        end > 0x100000000ull ||
        (ppu_vm_size && end > ppu_vm_size) ||
        base > UINTPTR_MAX - ea || base + ea > UINTPTR_MAX - 0x7Fu)
        return (s32)0x8041090Du;

    memset((void*)(base + ea), 0, 0x80u);
    return CELL_OK;
}

/* =========================================================================
 * Workload
 * =====================================================================*/

s32 cellSpursAddWorkload(CellSpurs* spurs, CellSpursWorkloadId* wid,
                         const void* pm, u32 sizePm, u64 data,
                         const u8* priority, u32 minContention,
                         u32 maxContention)
{
    if (!spurs || !wid)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    maxContention = spurs_clamp_contention(maxContention);
    /* spurs/wid/priority are guest EAs; pm stays a guest EA (it's the SPU
     * program address consumed later by the workload dispatch). */
    uint32_t spurs_ea = (uint32_t)(uintptr_t)spurs;
    struct SpursInst* si;
    s32 lock_rc = spurs_api_lock(spurs_ea, &si);
    if (lock_rc) return lock_rc;
    const u8* priority_h = GUEST_PTR(priority, const u8*);


    const u32 nwid = si->is2 ? SPURS_MAX_WID : 16u;
    for (u32 i = 0; i < nwid; i++) {
        if (!s_workloads[i].in_use) {
            spurs_scheduler_forget(i);
            si->idle[i] = 0;
            spu_lockline_lock();
            vm_base[spurs_ea + wkl_ready_off(i)] = 0;
            wkl_count_set(spurs_ea, SPURS_WKL_CURCONT, i, si->is2, 0);
            ef_w16(spurs_ea + wkl_signal_off(i),
                   (u16)(vm_read16(spurs_ea + wkl_signal_off(i)) & ~wkl_signal_bit(i)));
            ef_line_end(spurs_ea);
            s_workloads[i].in_use = 1;
            s_workloads[i].pm = pm;
            s_workloads[i].sizePm = sizePm;
            s_workloads[i].data = data;
            s_workloads[i].spurs_ea = spurs_ea;
            s_workloads[i].minContention = minContention;
            s_workloads[i].maxContention = maxContention;
            s_workloads[i].readyCount = 0;

            if (priority_h)
                memcpy(s_workloads[i].priority, priority_h, CELL_SPURS_MAX_SPU);
            else
                memset(s_workloads[i].priority, 1, CELL_SPURS_MAX_SPU);

            /* Publish the workload in the REAL BE instance so the game's
             * inlined kernel protocol (readyCount stores, signal bits, state
             * reads) and the policy module's own instance DMAs see it. */
            u32 info = spurs_ea + wkl_info_off(i);
            vm_write64(info + 0x00, (u64)(uintptr_t)pm);        /* addr */
            vm_write64(info + 0x08, data);                       /* arg  */
            vm_write32(info + 0x10, sizePm);                     /* size */
            vm_write32(info + 0x14, i << 24);                    /* uniqueId */
            for (int b = 0; b < 8; b++)
                *(vm_base + info + 0x18 + b) = priority_h ? priority_h[b] : 1;
            *(vm_base + spurs_ea + wkl_state_off(i)) = 2;        /* runnable */
            if (i < 16)   /* minimum contention has no second set */
                *(vm_base + spurs_ea + SPURS_WKL_MINCONT + i) = (u8)(minContention ? minContention : 1);
            wkl_count_set(spurs_ea, SPURS_WKL_MAXCONT, i, si->is2, maxContention ? maxContention : 1);
            vm_write32(spurs_ea + SPURS_WKL_ENABLED,
                       vm_read32(spurs_ea + SPURS_WKL_ENABLED) | (0x80000000u >> i));
            *(vm_base + spurs_ea + SPURS_SYSSRV_MSG) = 0xFF;

            /* wid out-param is guest BE */
            vm_write32((u32)(uintptr_t)wid, i);
            printf("[cellSpurs] AddWorkload(wid=%u, pm=%p, size=%u)\n",
                   i, pm, sizePm);
            spurs_api_unlock(si);
            return CELL_OK;
        }
    }

    spurs_api_unlock(si);
    return CELL_SPURS_CORE_ERROR_NOMEM;
}

/* Real (BE) CellSpursWorkloadAttribute offsets (libspurs layout; the game's
 * inlined SDK code writes the struct directly in guest memory, so it must be
 * read back big-endian at these offsets -- never through a native host struct
 * (see the BIG-ENDIAN WARNING in spurs_taskset.h). */
enum {
    WKATTR_REVISION   = 0x00,   /* be u32 */
    WKATTR_SDKVERSION = 0x04,   /* be u32 */
    WKATTR_PM         = 0x08,   /* be u32: policy-module image EA */
    WKATTR_SIZE       = 0x0C,   /* be u32: policy-module size */
    WKATTR_DATA       = 0x10,   /* be u64: workload data (jobchain/queue EA) */
    WKATTR_PRIORITY   = 0x18,   /* u8[8] */
    WKATTR_MIN_CONT   = 0x20,   /* be u32 */
    WKATTR_MAX_CONT   = 0x24,   /* be u32 */
    WKATTR_NAME_CLASS = 0x28,   /* be u32: char* EA */
    WKATTR_NAME_INST  = 0x2C,   /* be u32: char* EA */
    WKATTR_HOOK       = 0x30,   /* be u32 */
    WKATTR_HOOK_ARG   = 0x34,   /* be u32 */
};

static volatile u32 s_pmwatch_ea = 0, s_pmwatch_sz = 0;
static DWORD WINAPI pm_write_watch(LPVOID unused)
{
    (void)unused;
    u32 ea = s_pmwatch_ea, sz = s_pmwatch_sz;
    u32 last_exe = vm_read32(ea + 0xAF4), last_hot = vm_read32(ea + 0x7E4); /* 0x14f4, 0x11e4 */
    for (int t = 0; t < 6000; t++) {          /* ~60s at 10ms */
        u32 exe = vm_read32(ea + 0xAF4), hot = vm_read32(ea + 0x7E4);
        if ((exe != last_exe && exe != 0) || (hot != last_hot && hot != 0xFFFFFFFFu)) {
            fprintf(stderr, "[pm-watch] PM ASSEMBLED at ~%dms: exe@0x14f4 %08X->%08X hot@0x11e4 %08X->%08X\n",
                    t * 10, last_exe, exe, last_hot, hot);
            FILE* pf = fopen("lbp_spu/pm_wwsjob_complete.bin", "wb");
            if (pf) { fwrite(vm_base + ea, 1, sz, pf); fclose(pf);
                fprintf(stderr, "[pm-watch] wrote lbp_spu/pm_wwsjob_complete.bin (0x%X bytes)\n", sz); }
            return 0;
        }
        Sleep(10);
    }
    fprintf(stderr, "[pm-watch] PM NEVER assembled in 60s (exe@0x14f4=%08X hot@0x11e4=%08X) "
            "-> assembly is HLE'd/external\n", vm_read32(ea + 0xAF4), vm_read32(ea + 0x7E4));
    return 0;
}

s32 cellSpursAddWorkloadWithAttribute(CellSpurs* spurs,
                                       CellSpursWorkloadId* wid,
                                       const CellSpursWorkloadAttribute* attr)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    uint32_t attr_ea = (uint32_t)(uintptr_t)attr;

    /* Decode the REAL BE attribute from guest memory. */
    u32 pm_ea = vm_read32(attr_ea + WKATTR_PM);
    u32 pm_sz = vm_read32(attr_ea + WKATTR_SIZE);
    u64 data  = vm_read64(attr_ea + WKATTR_DATA);
    u32 minc  = vm_read32(attr_ea + WKATTR_MIN_CONT);
    u32 maxc  = vm_read32(attr_ea + WKATTR_MAX_CONT);
    u32 nmcls = vm_read32(attr_ea + WKATTR_NAME_CLASS);
    u32 nmins = vm_read32(attr_ea + WKATTR_NAME_INST);

    {   /* Layout ground truth: dump the raw attr words for the first few calls
         * (if the decode above prints nonsense, these bytes are the arbiter). */
        static int _n = 0;
        if (_n < 3) {
            printf("[cellSpurs] AddWorkloadWA attr=0x%08X raw:", attr_ea);
            for (int o = 0; o < 0x40; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32(attr_ea + o));
            }
            printf("\n");
        } else if (_n == 3) {
            printf("[cellSpurs] AddWorkloadWA raw dumps suppressed from here\n");
        }
        printf("[cellSpurs] AddWorkloadWA: pm=0x%08X size=%u data=0x%016llX minC=%u maxC=%u name=%s/%s\n",
               pm_ea, pm_sz, (unsigned long long)data, minc, maxc,
               nmcls ? (const char*)(vm_base + nmcls) : "-",
               nmins ? (const char*)(vm_base + nmins) : "-");
        if (_n == 0 && pm_ea && pm_ea < 0x10000000u) {
            printf("[cellSpurs] PM@0x%08X first 96B:", pm_ea);
            for (int o = 0; o < 96; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32(pm_ea + o));
            }
            printf("\n");
        }
        /* PM-COMPLETENESS PROBE (SPURS_PM_DUMP): the wwsjob job-manager PM is
         * ASSEMBLED at runtime -- the embedded ELF (LS 0xA00) has zero HOLES at
         * LS 0xAEE..0x11B0 and the executeStage lives at LS 0x14f4, both filled
         * by SPURS setup. Report whether OUR runtime's PM has that code or the
         * holes, and (once) write the whole image out so we can re-lift it. */
        if (getenv("SPURS_PM_DUMP") && pm_ea && pm_sz >= 0x2200 && pm_sz <= 0x4000) {
            u32 exe = vm_read32(pm_ea + 0xAF4);          /* LS 0x14f4 executeStage */
            int zeros = 0; for (u32 o = 0xEE; o < 0x7B0; o += 4)
                if (vm_read32(pm_ea + o) == 0) zeros += 4;
            fprintf(stderr, "[pm-dump] wid-PM ea=0x%08X sz=0x%X exe@+0xAF4=%08X (want 24F880ED) "
                    "holeZeros=%d/1730 -> %s\n", pm_ea, pm_sz, exe, zeros,
                    (exe == 0x24F880EDu ? "COMPLETE (we assemble it)"
                                        : zeros > 1000 ? "HOLEY (assembly skipped)" : "PARTIAL"));
            static int _dumped = 0;
            if (!_dumped) { _dumped = 1;
                FILE* pf = fopen("lbp_spu/pm_wwsjob_runtime.bin", "wb");
                if (pf) { fwrite(vm_base + pm_ea, 1, pm_sz, pf); fclose(pf);
                    fprintf(stderr, "[pm-dump] wrote lbp_spu/pm_wwsjob_runtime.bin (0x%X bytes)\n", pm_sz); }
                /* WRITE-WATCH: spawn a poller that reports if/when the PM's
                 * placeholder hot-loop (LS 0x11e4, currently 0xFFFFFFFF) and
                 * executeStage (LS 0x14f4, currently 0) get real code written by
                 * PPU code at runtime -> tells us whether our recompiled game
                 * assembles the PM (dump it) or the assembly is HLE'd away. */
                s_pmwatch_ea = pm_ea; s_pmwatch_sz = pm_sz;
                CreateThread(NULL, 1u << 18, pm_write_watch, NULL, 0, NULL);
            }
        }
        _n++;
    }

    /* Forward the BE-decoded values (priority as guest EA of the 8-byte table). */
    return cellSpursAddWorkload(spurs, wid, (const void*)(uintptr_t)pm_ea,
                               pm_sz, data,
                               (const u8*)(uintptr_t)(attr_ea + WKATTR_PRIORITY),
                               minc, maxc);
}

/* cellSpursGetWorkloadFlag(spurs, CellSpursWorkloadFlag** flag): the flag the
 * PPU stores 0 into to make the receiver workload ready. */
s32 cellSpursGetWorkloadFlag(u64 spurs_ea, u64 flag_pp)
{
    if (!spurs_ea || !flag_pp) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)flag_pp, (u32)spurs_ea + SPURS_WKL_FLAG);
    return CELL_OK;
}

/* _cellSpursWorkloadFlagReceiver(spurs, wid, is_set): name (or stop naming)
 * the workload a raised flag makes ready. One receiver at a time. */
s32 _cellSpursWorkloadFlagReceiver(u64 spurs_ea, u32 wid, u32 is_set)
{
    u32 ea = (u32)spurs_ea;
    if (!ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (ea & 0x7Fu) return CELL_SPURS_CORE_ERROR_ALIGN;
    const struct SpursInst* si = spurs_inst_find(ea);
    if (wid >= (si && si->is2 ? SPURS_MAX_WID : 16u)) return CELL_SPURS_CORE_ERROR_INVAL;
    if (!(vm_read32(ea + SPURS_WKL_ENABLED) & (0x80000000u >> wid)))
        return CELL_SPURS_CORE_ERROR_SRCH;
    s32 rc = CELL_OK;
    spu_lockline_lock();
    u8 receiver = vm_read8(ea + SPURS_WKL_FLAG_RECV);
    if (is_set ? receiver != 0xFF : receiver != wid) {
        rc = is_set ? CELL_SPURS_CORE_ERROR_BUSY : CELL_SPURS_CORE_ERROR_PERM;
    } else {
        ef_w32(ea + SPURS_WKL_FLAG_WORD, 0xFFFFFFFFu);
        *(vm_base + ea + SPURS_WKL_FLAG_RECV) = is_set ? (u8)wid : 0xFF;
    }
    ef_line_end(ea);
    printf("[cellSpurs] WorkloadFlagReceiver(spurs=0x%08X wid=%u set=%u) -> 0x%08X\n",
           ea, wid, is_set, (u32)rc);
    return rc;
}

/* The SDK-versioned workload-attribute initializer (the import the game links;
 * NID differs from the non-underscore inline wrapper). Args arrive raw in
 * r3..r10; writes the REAL BE layout so AddWorkloadWithAttribute round-trips. */
s32 _cellSpursWorkloadAttributeInitialize(u64 attr_ea, u32 revision, u32 sdkVersion,
                                          u64 pm_ea, u32 size, u64 data,
                                          u64 prio_ea, u32 minContention)
{
    if (!attr_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + WKATTR_REVISION,   revision);
    vm_write32((u32)attr_ea + WKATTR_SDKVERSION, sdkVersion);
    vm_write32((u32)attr_ea + WKATTR_PM,         (u32)pm_ea);
    vm_write32((u32)attr_ea + WKATTR_SIZE,       size);
    vm_write64((u32)attr_ea + WKATTR_DATA,       data);
    for (int i = 0; i < 8; i++)
        *(vm_base + (u32)attr_ea + WKATTR_PRIORITY + i) =
            prio_ea ? *(vm_base + (u32)prio_ea + i) : 0;
    vm_write32((u32)attr_ea + WKATTR_MIN_CONT, minContention);
    vm_write32((u32)attr_ea + WKATTR_MAX_CONT, 1);   /* 9th arg is beyond the 8-GPR adapter */
    vm_write32((u32)attr_ea + WKATTR_NAME_CLASS, 0);
    vm_write32((u32)attr_ea + WKATTR_NAME_INST,  0);
    vm_write32((u32)attr_ea + WKATTR_HOOK,     0);
    vm_write32((u32)attr_ea + WKATTR_HOOK_ARG, 0);
    printf("[cellSpurs] _WorkloadAttributeInitialize(attr=0x%08X pm=0x%08X size=%u data=0x%llX minC=%u)\n",
           (u32)attr_ea, (u32)pm_ea, size, (unsigned long long)data, minContention);
    return CELL_OK;
}

/* The ninth argument, maxContention, is on the guest stack, so the generic 8-GPR
 * adapter can't see it and the version above stores 1. That ran every WWS job
 * list on one SPU at a time: MLB The Show 16 sizes its mesh vertex rings for
 * several SPUs sharing a list, and with one they overflowed every frame and the
 * jobs waited on the GPU for ring space it could not free. */
#include "../../runtime/ppu/ppu_context.h"
static void hle_workload_attribute_initialize(ppu_context* ctx)
{
    s32 rc = _cellSpursWorkloadAttributeInitialize(ctx->gpr[3], (u32)ctx->gpr[4], (u32)ctx->gpr[5],
                                                   ctx->gpr[6], (u32)ctx->gpr[7], ctx->gpr[8],
                                                   ctx->gpr[9], (u32)ctx->gpr[10]);
    if (rc == CELL_OK) {
        u32 maxc = (u32)vm_read64((u32)ctx->gpr[1] + 112u);   /* first stack argument slot */
        vm_write32((u32)ctx->gpr[3] + WKATTR_MAX_CONT, maxc);
    }
    ctx->gpr[3] = (u64)(s64)rc;
}

extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
void cellSpurs_register_ctx_handlers(void)
{
    ps3_hle_register_ctx(ps3_compute_nid("_cellSpursWorkloadAttributeInitialize"),
                         "_cellSpursWorkloadAttributeInitialize", hle_workload_attribute_initialize);
}

s32 cellSpursWorkloadAttributeSetName(u64 attr_ea, u64 nameClass_ea, u64 nameInstance_ea)
{
    if (!attr_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + WKATTR_NAME_CLASS, (u32)nameClass_ea);
    vm_write32((u32)attr_ea + WKATTR_NAME_INST,  (u32)nameInstance_ea);
    printf("[cellSpurs] WorkloadAttributeSetName(attr=0x%08X, \"%s\", \"%s\")\n",
           (u32)attr_ea,
           nameClass_ea ? (const char*)(vm_base + (u32)nameClass_ea) : "-",
           nameInstance_ea ? (const char*)(vm_base + (u32)nameInstance_ea) : "-");
    return CELL_OK;
}

s32 cellSpursRemoveWorkload(CellSpurs* spurs, CellSpursWorkloadId wid)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    if (si->active[wid] || spurs_policy_release_workload(si->ea, wid)) {
        spurs_api_unlock(si); return CELL_SPURS_POLICY_MODULE_ERROR_BUSY;
    }
    s_workloads[wid].in_use = 0;
    vm_write8(si->ea + wkl_state_off(wid), 3);
    vm_write32(si->ea + SPURS_WKL_ENABLED,
               vm_read32(si->ea + SPURS_WKL_ENABLED) & ~(0x80000000u >> wid));
    spurs_scheduler_forget(wid);
    printf("[cellSpurs] RemoveWorkload(wid=%u)\n", wid);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursWorkloadAttributeInitialize(CellSpursWorkloadAttribute* attr,
                                         u32 revision, u32 sdkVersion,
                                         const void* pm, u32 sizePm,
                                         u64 data, const u8* priority,
                                         u32 minContention,
                                         u32 maxContention)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursWorkloadAttribute*);
    const u8* priority_h = GUEST_PTR(priority, const u8*);

    memset(attr, 0, sizeof(CellSpursWorkloadAttribute));
    attr->revision = revision;
    attr->sdkVersion = sdkVersion;
    attr->pm = (u64)(uintptr_t)pm;   /* pm kept as guest EA */
    attr->sizePm = sizePm;
    attr->data = data;
    attr->minContention = minContention;
    attr->maxContention = maxContention;

    if (priority_h)
        memcpy(attr->priority, priority_h, CELL_SPURS_MAX_SPU);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * The SPURS "kernel": a coordinator plus the configured virtual-SPU workers.
 *
 * The game kicks work by storing a nonzero wklReadyCount1[wid] byte or a
 * wklSignal1 bit into the instance — mostly with INLINED atomics (LBP never
 * calls an API for it beyond cellSpursReadyCountStore). The kernel thread
 * polls those real BE fields, consumes one ready unit (decrement / clear the
 * signal bit), and runs the workload's policy module to completion via
 * spu_run_policy_module. Work that arrives without a kick is found by idle
 * probes (spurs_idle_max).
 *
 * SPURS_IDLE_PROBE=0 admits the way the real kernel does instead: no probes,
 * and the ready count is not spent on admission. It is the number of SPUs the
 * workload asks for; the workload stays runnable while the count exceeds its
 * contention, and its own policy module stores it back to zero when it runs out
 * of work. Signal bits and the workload flag are consumed on admission either
 * way. Resistance 3's WWS job manager needs it: it asks once with a count of 1,
 * clears it when the list is drained, and asserts (IsListFinished) when it
 * finds its workload still contended by a probe.
 * -----------------------------------------------------------------------*/
typedef struct {
    spu_lifted_entry_fn fn;
    int                 image_id;
    int                 host_priority;
    int                 resolved;   /* 0=not tried, 1=found, -1=missing */
} WklPm;
static WklPm s_wkl_pm[SPURS_MAX_WID];

/* ponytail: one module; a table if a title has two with a deadline. */
static uint64_t s_pm_priority_fp;
static int s_pm_priority;
void cellSpurs_set_module_priority(u64 fingerprint, int host_priority)
{
    s_pm_priority_fp = fingerprint;
    s_pm_priority = host_priority;
}

static WklPm* spurs_resolve_pm(u32 wid)
{
    WklPm* r = &s_wkl_pm[wid];
    if (r->resolved) return r->resolved > 0 ? r : NULL;
    SpursWorkload* w = &s_workloads[wid];
    uint64_t fp = spu_workload_fingerprint(vm_base + (uint32_t)(uintptr_t)w->pm,
                                           w->sizePm);
    r->fn = spu_workload_find_img(fp, &r->image_id);
    r->host_priority = fp == s_pm_priority_fp ? s_pm_priority : THREAD_PRIORITY_NORMAL;
    r->resolved = r->fn ? 1 : -1;
    if (r->fn)
        printf("[cellSpurs] wid=%u PM resolved (fp=0x%016llX image=%d)\n",
               wid, (unsigned long long)fp, r->image_id);
    else {
        printf("[cellSpurs] wid=%u PM NOT LIFTED (fp=0x%016llX size=%u) -- workload will not run\n",
               wid, (unsigned long long)fp, w->sizePm);
        /* SPU_DUMP_MISS=<dir>: write the PM exactly as fingerprinted, like the
         * two miss paths in spu_workload.c. This path refused the workload
         * before either of those ran, so an unlifted PM was never captured. */
        const char* dir = getenv("SPU_DUMP_MISS");
        if (dir && *dir) {
            char path[512];
            snprintf(path, sizeof(path), "%s/spujob_%016llX_%u.bin",
                     dir, (unsigned long long)fp, w->sizePm);
            FILE* f = fopen(path, "wb");
            if (f) {
                fwrite(vm_base + (uint32_t)(uintptr_t)w->pm, 1, w->sizePm, f);
                fclose(f);
                printf("[cellSpurs] wid=%u PM dumped to %s\n", wid, path);
            }
        }
    }
    return r->fn ? r : NULL;
}

/* SPURS_IDLE_PROBE=0: real-kernel admission (see above). Only a ready count
 * above the workload's contention, a signal bit or the workload flag admits a
 * policy module; the count is left as the guest wrote it. */
static int spurs_real_admission(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char* e = getenv("SPURS_IDLE_PROBE");
        s_on = e && *e == '0';
    }
    return s_on;
}

/* SPURS_IDLE_MAX=<n> (default 4, 0..8): cap of the idle back-off, as log2 of
 * the pass cadence. A module run that finds no work doubles its workload's probe
 * interval up to every 2^n-th kernel pass. Work that arrives without a kick is
 * found only by those probes, and a chain of such workloads, each backed off,
 * pays up to 2^n passes per link. 0 probes every enabled workload every pass. */
static u32 spurs_idle_max(void)
{
    static int s_max = -1;
    if (s_max < 0) {
        const char* e = getenv("SPURS_IDLE_MAX");
        int v = e && *e ? atoi(e) : 4;
        s_max = v < 0 ? 0 : v > 8 ? 8 : v;
    }
    return (u32)s_max;
}

/* One persistent worker for each configured virtual SPU. A waiting policy
 * occupies only its own slot; a later runnable producer can use another slot.
 * Admission and lifecycle state are serialized per instance. Guest execution
 * never runs under that lock, and only a genuine return releases contention. */
/* PS3RECOMP_SPURS_WORKER_WAKE=1 (default off; read before an instance's
 * threads start): each policy-module worker sleeps on its own condition
 * variable and a dispatch wakes only the worker it filled. Off, the
 * coordinator and every worker share the instance's variable, and each
 * dispatch, module return and request-line commit wakes all of them: the idle
 * workers then queue for the instance lock in front of the one worker that was
 * given work, find nothing, and sleep again. The instance's variable keeps
 * waking the coordinator either way. Admission is unchanged. */
static int s_spurs_worker_wake = -1;
static unsigned long long s_spurs_idle_worker_wakes;   /* atomic: woke with nothing to run */
static void spurs_worker_wake_option_read(void)
{
    if (s_spurs_worker_wake >= 0) return;
    const char* e = getenv("PS3RECOMP_SPURS_WORKER_WAKE");
    s_spurs_worker_wake = e && !strcmp(e, "1");
}
static CONDITION_VARIABLE* spurs_worker_cv(struct SpursInst* si, struct SpursPmSlot* slot)
{
    return s_spurs_worker_wake > 0 ? &slot->wake : &si->wake;
}
/* Stop, or a start that failed: every worker and the coordinator. */
static void spurs_wake_all(struct SpursInst* si)
{
    spurs_kick(si);
    WakeAllConditionVariable(&si->wake);
    for (u32 sn = 0; sn < si->nspus && sn < 6u; sn++) WakeAllConditionVariable(&si->slots[sn].wake);
}

static DWORD WINAPI spurs_pm_worker(LPVOID p)
{
    struct SpursPmSlot* slot = (struct SpursPmSlot*)p;
    ps3_thread_name("spurs pm");
    struct SpursInst* si = slot->instance;
#ifdef _WIN32
    { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); }
#endif
    ps3_tprof_thread('S', (uint32_t)slot->spu_num);
    AcquireSRWLockExclusive(&si->lock);
    for (;;) {
        while (!slot->busy && !si->stopping) {
            SleepConditionVariableSRW(spurs_worker_cv(si, slot), &si->lock, INFINITE, 0);
            if (!slot->busy && !si->stopping)
                __atomic_fetch_add(&s_spurs_idle_worker_wakes, 1ull, __ATOMIC_RELAXED);
        }
        if (si->stopping && !slot->busy) break;
        t_spurs_scheduler_write = 0;   /* the module's own writes are requests */
        ReleaseSRWLockExclusive(&si->lock);
        const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
        const uint64_t tr_t0 = ps3_trace_begin();
        spu_run_policy_module(slot->fn, slot->image_id, slot->pm, slot->pm_size,
                              slot->data, slot->wid, slot->ea, slot->spu_num);
        ps3_trace_end(tr_t0, PS3_TR_SPU_POLICY, (uint32_t)slot->image_id, slot->wid);
        if (ft_t0)   /* PS3_FTRACE: SPURS SPUs never block on a channel, so their busy time is the module run */
            ps3_ft_span(PS3_FT_SPU_BUSY, slot->spu_num, (uint32_t)slot->image_id, slot->wid, ft_t0, ps3_ft_now());
        extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls;
        unsigned polls = g_spurs_pm_polls;
        AcquireSRWLockExclusive(&si->lock);
        t_spurs_scheduler_write = 1;   /* the bookkeeping below */
        u32 wid = slot->wid;
        if (si->active[wid]) si->active[wid]--;
        spu_lockline_lock();
        wkl_count_set(slot->ea, SPURS_WKL_CURCONT, wid, si->is2, si->active[wid]);
        ef_line_end(slot->ea);
        if (polls) si->idle[wid] = 0;
        else if (si->idle[wid] < spurs_idle_max()) si->idle[wid]++;
        slot->busy = 0;
        spurs_kick(si);                        /* contention changed */
        WakeAllConditionVariable(&si->wake);   /* WaitForWorkloadShutdown */
    }
    ReleaseSRWLockExclusive(&si->lock);
    ps3_tprof_thread_exit();
    return 0;
}

#ifndef SPURS_PASS_MS
#define SPURS_PASS_MS 1   /* the coordinator's timed pass, for the idle probes */
#endif
static DWORD WINAPI spurs_kernel_thread(LPVOID p)
{
    struct SpursInst* si = (struct SpursInst*)p;
    ps3_thread_name("spurs kernel");
    t_spurs_scheduler_write = 1;   /* every write this thread makes is bookkeeping */
    int disabled = getenv("PS3_NO_SPURS_PM") != NULL;
    unsigned kick_run = 0;
    AcquireSRWLockExclusive(&si->lock);
    while (!si->stopping) {
        /* A request line committed during the last pass: look again now. Such a
         * pass serves only requested workloads and leaves pass_no alone, so the
         * idle back-off probes keep their cadence however often SPUs write the
         * line (a probed policy module that writes it cannot feed itself more
         * probes). Every 16th kick pass in a row is a full one, so a steady
         * stream of commits cannot starve the probes either. */
        int kick_pass = 0;
        AcquireSRWLockExclusive(&si->kick_lock);
        if (si->kick) {
            si->kick = 0;
            ReleaseSRWLockExclusive(&si->kick_lock);
            kick_pass = ++kick_run < 16;
        } else {
            ReleaseSRWLockExclusive(&si->lock);
            SleepConditionVariableSRW(&si->kick_cv, &si->kick_lock, SPURS_PASS_MS, 0);
            si->kick = 0;   /* this full pass reads the line after any commit that woke it */
            ReleaseSRWLockExclusive(&si->kick_lock);
            AcquireSRWLockExclusive(&si->lock);
        }
        if (!kick_pass) kick_run = 0;
        if (si->stopping) break;
        if (disabled) continue;
        u32 ea = si->ea;
        AcquireSRWLockExclusive(&s_workload_registry_lock);
        if (!kick_pass) si->pass_no++;
        u32 enabled = vm_read32(ea + SPURS_WKL_ENABLED);
        for (u32 sn = 0; sn < si->nspus; sn++) {
            struct SpursPmSlot* slot = &si->slots[sn];
            if (slot->busy) continue;
            const u32 nwid = si->is2 ? SPURS_MAX_WID : 16u;
            for (u32 checked = 0; checked < nwid; checked++) {
                u32 wid = si->cursor % nwid;
                si->cursor = (wid + 1) % nwid;
                if (!(enabled & (0x80000000u >> wid)) ||
                    vm_read8(ea + wkl_state_off(wid)) != 2 ||
                    !s_workloads[wid].in_use || s_workloads[wid].spurs_ea != ea)
                    continue;
                if (!vm_read8(ea + wkl_info_off(wid) + 0x18 + sn))
                    continue; /* priority zero makes this physical lane ineligible */
                u32 maxcont = wkl_count_get(ea, SPURS_WKL_MAXCONT, wid, si->is2);
                if (!maxcont || si->active[wid] >= maxcont) continue;
                WklPm* pm = spurs_resolve_pm(wid);
                if (!pm) continue;
                u32 signal = vm_read16(ea + wkl_signal_off(wid));
                u32 ready = vm_read8(ea + wkl_ready_off(wid));
                /* The workload flag: the PPU stores 0 into it to make the
                 * receiver workload ready (cellSpursGetWorkloadFlag). */
                int flagged = vm_read8(ea + SPURS_WKL_FLAG_RECV) == wid &&
                              vm_read32(ea + SPURS_WKL_FLAG_WORD) == 0;
                const int real = spurs_real_admission();
                int kicked = (real ? ready > si->active[wid] : ready != 0) ||
                             (signal & wkl_signal_bit(wid)) || flagged;
                if (kicked) si->idle[wid] = 0;
                if (!kicked && (kick_pass || real || (si->pass_no & ((1u << si->idle[wid]) - 1))))
                    continue;
                spu_lockline_lock();
                ready = vm_read8(ea + wkl_ready_off(wid));
                signal = vm_read16(ea + wkl_signal_off(wid));
                if (ready && !real) vm_base[ea + wkl_ready_off(wid)] = (u8)(ready - 1);
                if (signal & wkl_signal_bit(wid))
                    ef_w16(ea + wkl_signal_off(wid), (u16)(signal & ~wkl_signal_bit(wid)));
                if (vm_read8(ea + SPURS_WKL_FLAG_RECV) == wid)
                    ef_w32(ea + SPURS_WKL_FLAG_WORD, 0xFFFFFFFFu);
                ef_line_end(ea);
                slot->fn = pm->fn; slot->image_id = pm->image_id;
                /* Before the wake: a worker that raised itself would first wait
                 * for a CPU at its old priority, which is most of the delay. */
                if (slot->host_priority != pm->host_priority)
                    SetThreadPriority(slot->thread, slot->host_priority = pm->host_priority);
                slot->pm = vm_base + (u32)(uintptr_t)s_workloads[wid].pm;
                slot->pm_size = s_workloads[wid].sizePm;
                slot->data = vm_read64(ea + wkl_info_off(wid) + 8);
                slot->wid = wid; slot->ea = ea;
                si->active[wid]++;
                spu_lockline_lock();
                wkl_count_set(ea, SPURS_WKL_CURCONT, wid, si->is2, si->active[wid]);
                ef_line_end(ea);
                slot->busy = 1;
                if (s_spurs_worker_wake > 0) WakeConditionVariable(&slot->wake);
                else                         WakeAllConditionVariable(&si->wake);
                break;
            }
        }
        ReleaseSRWLockExclusive(&s_workload_registry_lock);
    }
    ReleaseSRWLockExclusive(&si->lock);
    return 0;
}

static s32 spurs_scheduler_start(struct SpursInst* si)
{
    si->stopping = 0; si->cursor = si->pass_no = 0; si->kick = 0;
    { extern void (*g_spu_line_commit_hook)(uint32_t);
      g_spu_line_commit_hook = spurs_commit_hook;
      g_rsx_main_release_hook = spurs_line_committed; }
    memset(si->active, 0, sizeof(si->active));
    memset(si->idle, 0, sizeof(si->idle));
    spurs_worker_wake_option_read();
    for (u32 sn = 0; sn < si->nspus; sn++) {
        struct SpursPmSlot* slot = &si->slots[sn];
        const CONDITION_VARIABLE wake = slot->wake;   /* kept across restarts */
        memset(slot, 0, sizeof(*slot));
        slot->wake = wake;
        slot->instance = si; slot->spu_num = sn;
        slot->thread = CreateThread(NULL, 1u << 20, spurs_pm_worker, slot, 0, NULL);
        if (!slot->thread) goto failed;
    }
    si->coordinator = CreateThread(NULL, 1u << 20, spurs_kernel_thread, si, 0, NULL);
    if (!si->coordinator) goto failed;
    if (s_spurs_store_wake < 0) {
        const char* e = getenv("PS3RECOMP_SPURS_STORE_WAKE");
        s_spurs_store_wake = e && !strcmp(e, "1");
    }
    if (s_spurs_store_wake) spurs_request_watch(si, 1);
    return CELL_OK;
failed:
    AcquireSRWLockExclusive(&si->lock);
    si->stopping = 1; spurs_wake_all(si);
    ReleaseSRWLockExclusive(&si->lock);
    for (u32 sn = 0; sn < si->nspus; sn++) {
        HANDLE h = si->slots[sn].thread;
        if (h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); si->slots[sn].thread = NULL; }
    }
    AcquireSRWLockExclusive(&si->lock);
    si->kernel_live = 0; si->stopping = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_SPURS_CORE_ERROR_NOMEM;
}

static s32 spurs_scheduler_stop(struct SpursInst* si, u32 ea)
{
    AcquireSRWLockExclusive(&si->lock);
    if (si->ea != ea || !si->kernel_live) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_STAT; }
    if (si->stopping || si->starting) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_BUSY; }
    for (u32 wid = 0; wid < SPURS_MAX_WID; wid++)
        if (si->active[wid]) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_BUSY; }
    si->stopping = 1; spurs_wake_all(si);
    ReleaseSRWLockExclusive(&si->lock);
    if (si->coordinator) { WaitForSingleObject(si->coordinator, INFINITE); CloseHandle(si->coordinator); si->coordinator = NULL; }
    for (u32 sn = 0; sn < si->nspus; sn++) {
        HANDLE h = si->slots[sn].thread;
        if (h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); si->slots[sn].thread = NULL; }
    }
    spurs_request_watch(si, 0);   /* after the threads have joined */
    AcquireSRWLockExclusive(&si->lock);
    si->kernel_live = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_OK;
}

static void spurs_scheduler_forget(u32 wid)
{
    memset(&s_wkl_pm[wid], 0, sizeof(s_wkl_pm[wid]));
}

static void spurs_scheduler_retire(u32 ea)
{
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    for (u32 wid = 0; wid < SPURS_MAX_WID; wid++)
        if (s_workloads[wid].in_use && s_workloads[wid].spurs_ea == ea) {
            memset(&s_workloads[wid], 0, sizeof(s_workloads[wid]));
            spurs_scheduler_forget(wid);
        }
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
}

s32 cellSpursReadyCountStore(CellSpurs* spurs, CellSpursWorkloadId wid,
                             u32 value)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    s_workloads[wid].readyCount = value;
    /* The real store: the instance byte the kernel (poll thread) watches. */
    vm_write8(si->ea + wkl_ready_off(wid), (u8)value);
    {   static int _n = 0;
        if (_n < 32)
            printf("[cellSpurs] ReadyCountStore(wid=%u, value=%u)\n", wid, value);
        else if (_n == 32)
            printf("[cellSpurs] ReadyCountStore further logs suppressed\n");
        _n++;
    }
    spurs_api_unlock(si);
    return CELL_OK;
}

static s32 spurs_ready_exchange(CellSpurs* spurs, CellSpursWorkloadId wid,
                                 u32* old, u32 compare, u32 value, int conditional)
{
    if (!spurs || !old) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }
    spu_lockline_lock();
    u8 previous = vm_read8(si->ea + wkl_ready_off(wid));
    if (!conditional || previous == compare) {
        vm_base[si->ea + wkl_ready_off(wid)] = (u8)value;
        s_workloads[wid].readyCount = value;
        ef_line_end(si->ea);
    } else spu_lockline_unlock();
    vm_write32((u32)(uintptr_t)old, previous);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursReadyCountSwap(CellSpurs* spurs, CellSpursWorkloadId wid,
                            u32* old, u32 value)
{ return spurs_ready_exchange(spurs, wid, old, 0, value, 0); }

s32 cellSpursReadyCountCompareAndSwap(CellSpurs* spurs, CellSpursWorkloadId wid,
                                      u32* old, u32 compare, u32 value)
{ return spurs_ready_exchange(spurs, wid, old, compare, value, 1); }

s32 cellSpursWakeUp(CellSpurs* spurs)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    /* Work is admitted only by the coordinator, including explicit wakes. */
    memset(si->idle, 0, sizeof(si->idle));
    spurs_api_unlock(si);
    return CELL_OK;
}

/* =========================================================================
 * Event flags
 * =====================================================================*/

s32 cellSpursEventFlagInitialize(CellSpursTaskset* taskset,
                                 CellSpursEventFlag* eventFlag,
                                 u32 clearMode, u32 direction)
{
    /* All pointers are raw guest EAs; the flag lives in guest memory in the
     * REAL BE layout (the SPU task library DMAs this exact struct). */
    uint32_t eventFlag_ea = (uint32_t)(uintptr_t)eventFlag;
    uint32_t taskset_ea   = (uint32_t)(uintptr_t)taskset;

    if (!eventFlag_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (eventFlag_ea & 0x7F)
        return CELL_SPURS_TASK_ERROR_ALIGN;

    /* Re-initialization: recycle the sync slot. */
    EventFlagSync* old = ef_sync_find(eventFlag_ea);
    if (old) ef_sync_free(old);

    for (uint32_t o = 0; o < EF_GUEST_SIZE; o += 8)
        vm_write64(eventFlag_ea + o, 0);
    vm_write8(eventFlag_ea + EF_DIRECTION,  (uint8_t)direction);
    vm_write8(eventFlag_ea + EF_CLEAR_MODE, (uint8_t)clearMode);
    /* addr = the owning taskset (isIwl=0); SPU-side Set uses it to find whom
     * to signal, and our Set hook passes it to spu_taskset_signal_task. */
    vm_write8(eventFlag_ea + EF_IS_IWL, 0);
    vm_write64(eventFlag_ea + EF_ADDR, (uint64_t)taskset_ea);

    EventFlagSync* sync = ef_sync_alloc(eventFlag_ea);
    if (!sync) {
        printf("[cellSpurs] EventFlagInitialize: no free sync slots!\n");
        return CELL_SPURS_TASK_ERROR_NOMEM;
    }

    printf("[cellSpurs] EventFlagInitialize(clearMode=%u, direction=%u) flagEA=0x%08X taskset=0x%08X\n",
           clearMode, direction, eventFlag_ea, taskset_ea);
    return CELL_OK;
}

s32 cellSpursEventFlagAttachLv2EventQueue(CellSpursEventFlag* eventFlag)
{
    eventFlag = GUEST_PTR(eventFlag, CellSpursEventFlag*);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    printf("[cellSpurs] EventFlagAttachLv2EventQueue()\n");
    return CELL_OK;
}

s32 cellSpursEventFlagDetachLv2EventQueue(CellSpursEventFlag* eventFlag)
{
    eventFlag = GUEST_PTR(eventFlag, CellSpursEventFlag*);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    printf("[cellSpurs] EventFlagDetachLv2EventQueue()\n");
    return CELL_OK;
}

s32 cellSpursEventFlagSet(CellSpursEventFlag* eventFlag, u16 bits)
{
    uint32_t ea = (uint32_t)(uintptr_t)eventFlag;
    if (!ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    { static unsigned _n=0; if (_n++ < 40 || (_n%1000)==0)   /* unsigned: periodic, wrapping is defined */
        fprintf(stderr, "[cellSpurs] EventFlagSet#%u flagEA=0x%08X bits=0x%04X "
                "events=0x%04X used=0x%04X pend=0x%04X mode=0x%04X\n",
                _n, ea, (unsigned)bits,
                vm_read16(ea + EF_EVENTS), vm_read16(ea + EF_SPU_USED_SLOTS),
                vm_read16(ea + EF_SPU_PENDING_RECV), vm_read16(ea + EF_SPU_WAIT_MODE)); }

    ef_lock(sync);
    spurs_ef_set_locked(ea, bits);
    ef_broadcast(sync);
    ef_unlock(sync);

    return CELL_OK;
}

/* SPURS_EF_STATS=1: per flag, how many PPU waits completed in the last 5 s
 * and their mean / max duration -- one SPU task round trip each. */
static void ef_wait_stats(uint32_t ea, long long t0)
{
    static int on = -1; if (on < 0) on = getenv("SPURS_EF_STATS") ? 1 : 0;
    if (!on) return;
    static uint32_t fea[8]; static unsigned n[8]; static double sum[8], mx[8];
    static long long last; static SRWLOCK lk = SRWLOCK_INIT;
    LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    double us = (now.QuadPart - t0) * 1e6 / (double)f.QuadPart;
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < 8; i++)
        if (fea[i] == ea || !fea[i]) { fea[i] = ea; n[i]++; sum[i] += us; if (us > mx[i]) mx[i] = us; break; }
    if (!last) last = now.QuadPart;
    if ((now.QuadPart - last) > 5 * f.QuadPart) {
        for (int i = 0; i < 8 && fea[i]; i++) {
            fprintf(stderr, "[ef-stats] flag=0x%08X waits=%.1f/s mean=%.0fus max=%.0fus%c",
                    fea[i], n[i] * (double)f.QuadPart / (now.QuadPart - last),
                    n[i] ? sum[i] / n[i] : 0.0, mx[i], 10);
            n[i] = 0; sum[i] = mx[i] = 0;
        }
        last = now.QuadPart;
    }
    ReleaseSRWLockExclusive(&lk);
}

s32 cellSpursEventFlagWait(CellSpursEventFlag* eventFlag, u16* bits,
                           u32 mode)
{
    uint32_t ea      = (uint32_t)(uintptr_t)eventFlag;
    uint32_t bits_ea = (uint32_t)(uintptr_t)bits;
    if (!ea || !bits_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    u16 pattern = vm_read16(bits_ea);

    ef_lock(sync);

    /* Block until the requested bit pattern is satisfied in the GUEST struct
     * (BE events word at +0x00) — set by an SPU task (lifted code / taskset
     * syscall) or another PPU thread. Poll-based: ef_wait_timed ticks re-read
     * guest memory, so task-side PUTLLC stores are observed without needing
     * the real lv2-event-queue notification path.
     *
     * A wait the SPU never satisfies is a REAL deadlock and must present as
     * one — that is the signal naming the workload that is not executing.
     * SPURS_EF_FORCE=1 restores the old fake for A/B comparison only. */
    static int s_force = -1;
    if (s_force < 0) s_force = getenv("SPURS_EF_FORCE") ? 1 : 0;
    unsigned waits = 0;
    u16 current;
    __atomic_add_fetch(&s_ef_ppu_waiters, 1, __ATOMIC_SEQ_CST);
    LARGE_INTEGER ef_t0; QueryPerformanceCounter(&ef_t0);
    for (;;) {
        current = vm_read16(ea + EF_EVENTS);

        if (mode == CELL_SPURS_EVENT_FLAG_AND) {
            if ((current & pattern) == pattern)
                break;
        } else {
            /* OR mode: any requested bit set */
            if ((current & pattern) != 0)
                break;
        }

        if (!ef_wait_timed(sync, 2)) {
            /* Report the stall once per second, naming what would have to run. */
            if (++waits % 500 == 0) {
                static int _n = 0;
                if (_n < 24) { _n++;
                    fprintf(stderr, "[cellSpurs] EventFlagWait BLOCKED tid=%lu %us on pattern 0x%04X "
                                    "(mode=%s, bits=0x%04X) flagEA=0x%08X -- waiting for an SPU "
                                    "workload to cellSpursEventFlagSet it\n",
                            (unsigned long)GetCurrentThreadId(), waits / 500, pattern,
                            mode == CELL_SPURS_EVENT_FLAG_AND ? "AND" : "OR",
                            current, ea);
                    fflush(stderr);
                }
            }
            if (s_force && waits >= 1000) {
                fprintf(stderr, "[cellSpurs] EventFlagWait: SPURS_EF_FORCE -- faking pattern "
                                "0x%04X (NOT real; A/B only)\n", pattern);
                vm_write16(ea + EF_EVENTS, (u16)(current | pattern));
            }
        }
    }

    __atomic_sub_fetch(&s_ef_ppu_waiters, 1, __ATOMIC_SEQ_CST);
    ef_wait_stats(ea, ef_t0.QuadPart);
    /* Hand back the observed bits; consume the received ones on AUTO clear. */
    vm_write16(bits_ea, current);
    u16 received = (mode == CELL_SPURS_EVENT_FLAG_AND) ? pattern
                                                       : (u16)(current & pattern);
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 40))
        fprintf(stderr, "[cellSpurs] EventFlagWait WAKE tid=%lu flagEA=0x%08X "
                "pattern=0x%04X got=0x%04X (waits=%u)\n",
                (unsigned long)GetCurrentThreadId(), ea, pattern, current, waits); }
    if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO) {
        /* Clear from the CURRENT word: bits an SPU set since `current` was
         * read must survive. */
        spu_lockline_lock();
        ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~received));
        ef_line_end(ea);
    }

    ef_unlock(sync);

    return CELL_OK;
}

s32 cellSpursEventFlagTryWait(CellSpursEventFlag* eventFlag, u16* bits,
                              u32 mode)
{
    uint32_t ea      = (uint32_t)(uintptr_t)eventFlag;
    uint32_t bits_ea = (uint32_t)(uintptr_t)bits;
    if (!ea || !bits_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    u16 pattern = vm_read16(bits_ea);

    ef_lock(sync);

    u16 current = vm_read16(ea + EF_EVENTS);

    if (mode == CELL_SPURS_EVENT_FLAG_AND) {
        if ((current & pattern) != pattern) {
            ef_unlock(sync);
            return CELL_SPURS_TASK_ERROR_BUSY;
        }
    } else {
        if ((current & pattern) == 0) {
            ef_unlock(sync);
            return CELL_SPURS_TASK_ERROR_BUSY;
        }
    }

    vm_write16(bits_ea, current);
    u16 received = (mode == CELL_SPURS_EVENT_FLAG_AND) ? pattern
                                                       : (u16)(current & pattern);
    if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO) {
        spu_lockline_lock();
        ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~received));
        ef_line_end(ea);
    }

    ef_unlock(sync);
    return CELL_OK;
}

s32 cellSpursEventFlagClear(CellSpursEventFlag* eventFlag, u16 bits)
{
    uint32_t ea = (uint32_t)(uintptr_t)eventFlag;
    if (!ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    ef_lock(sync);
    spu_lockline_lock();
    ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~bits));
    ef_line_end(ea);
    ef_unlock(sync);

    return CELL_OK;
}

s32 cellSpursEventFlagGetDirection(CellSpursEventFlag* eventFlag,
                                   u32* direction)
{
    uint32_t ea     = (uint32_t)(uintptr_t)eventFlag;
    uint32_t dir_ea = (uint32_t)(uintptr_t)direction;
    if (!ea || !dir_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    vm_write32(dir_ea, vm_read8(ea + EF_DIRECTION));
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Additional functions needed by Tokyo Jungle (from RPCS3 audit)
 * -----------------------------------------------------------------------*/

/* _cellSpursEventFlagInitialize — internal init with more parameters */
s32 _cellSpursEventFlagInitialize(void* spurs, void* taskset,
                                    CellSpursEventFlag* eventFlag,
                                    u32 clearMode, u32 direction)
{
    printf("[cellSpurs] _EventFlagInitialize(clearMode=%u, dir=%u)\n",
           clearMode, direction);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    /* Forward raw guest pointers; cellSpursEventFlagInitialize translates them
     * (translating here too would double-translate -> out-of-bounds). */
    s32 rc = cellSpursEventFlagInitialize((CellSpursTaskset*)taskset, eventFlag, clearMode, direction);
    if (!rc && !taskset && spurs) {   /* cellSpursEventFlagInitializeIWL */
        const uint32_t ea = (uint32_t)(uintptr_t)eventFlag;
        vm_write8(ea + EF_IS_IWL, 1);
        vm_write64(ea + EF_ADDR, (uint64_t)(uint32_t)(uintptr_t)spurs);
    }
    return rc;
}

/* _cellSpursSendSignal — internal signal delivery */
s32 _cellSpursSendSignal(void* taskset, u32 taskId)
{
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 16))
        printf("[cellSpurs] _SendSignal(taskset=0x%08X id=%u)\n", taskset_ea, taskId);
    /* Real delivery now that SPU tasks execute (comment was stale). */
    if (taskset_ea) spu_taskset_signal_task(taskset_ea, taskId);
    return CELL_OK;
}

/* =========================================================================
 * Job chains (LBP's render path: the game emits SPURS job descriptors and
 * chains them via u64 command words; the jobchain policy module walks the
 * chain on SPU). Facts-first bring-up: decode + log the REAL BE guest
 * structures at the SDK offsets; execution wiring lands once the logged
 * shapes confirm the descriptor formats.
 * =====================================================================*/

/* Real (BE) CellSpursJobChainAttribute offsets. */
enum {
    JCATTR_REVISION   = 0x00,   /* be u32 */
    JCATTR_SDKVERSION = 0x04,   /* be u32 */
    JCATTR_ENTRY      = 0x08,   /* be u32: EA of the first jobchain command word */
    JCATTR_SIZE_DESC  = 0x0C,   /* be u16: sizeJobDescriptor */
    JCATTR_MAX_GRAB   = 0x0E,   /* be u16: maxGrabbedJob */
    JCATTR_PRIORITY   = 0x10,   /* u8[8] */
    JCATTR_MAX_CONT   = 0x18,   /* be u32 */
    JCATTR_AUTO_RDY   = 0x1C,   /* u8 bool: autoReadyCount */
    JCATTR_TAG1       = 0x20,   /* be u32 */
    JCATTR_TAG2       = 0x24,   /* be u32 */
    JCATTR_FIXED_MEM  = 0x28,   /* u8 bool */
    JCATTR_MAX_SIZE_D = 0x2C,   /* be u32 */
    JCATTR_INIT_SPU   = 0x30,   /* be u32 */
    JCATTR_NAME       = 0x34,   /* be u32: char* EA (SetName) */
};

/* Host-side jobchain registry (the CellSpursJobChain guest struct is opaque
 * to the game; we track what we need beside it). */
#define MAX_JOBCHAINS 32
static struct {
    u32 jc_ea;        /* CellSpursJobChain EA (0 = free) */
    u32 entry_ea;     /* first command word EA */
    u16 size_desc;
    u16 max_grab;
    u32 max_cont;     /* maxContention: SPUs that may work on the chain at once */
    u32 nspus;        /* SPUs of the SPURS instance the chain was created on    */
    long inflight;    /* jobs handed to the job threads, not finished (s_jcq_lock) */
    int claim_next;   /* next job of this walk that may claim an SPU  (s_jc_spu_lock) */
    int done_next;    /* next job whose completion may be announced   (s_jc_spu_lock) */
    int run_count;
    volatile long running;   /* 1 while a host thread walks this chain */
    /* Where the chain stands between walks (see jc_thread). */
    u32 pc, ret_pc;          /* next command; CALL return address           */
    u64 halt_cmd;            /* the END/RET/ABORT word the last walk stopped on */
    int halted;              /* ... and it is still at pc                     */
    volatile long kicked;    /* a Run/Kick that no walk has taken up yet      */
    volatile long from_entry;/* Join/Shutdown: the next walk starts at entry  */
    int appended;            /* has carried on from a replaced END (see jc_thread) */
    u8  spu_mask;     /* SPUs the priority table lets run the chain (0 = no table) */
    volatile long stand_in;  /* a job of this chain could not report for itself */
} s_jobchains[MAX_JOBCHAINS];

static void jc_dump_commands(const char* tag, u32 ea, int max_words)
{
    printf("[cellSpurs] %s chain@0x%08X commands:", tag, ea);
    for (int i = 0; i < max_words; i++) {
        u64 cmd = vm_read64(ea + (u32)i * 8);
        printf("\n    [%2d] 0x%016llX", i, (unsigned long long)cmd);
        if (cmd == 0) { printf(" (halt/empty)"); break; }
    }
    printf("\n");
}

/* SDK ABI (cell/spurs/job_chain.h): the REVISIONS come first -- attr is r5.
 *   _cellSpursJobChainAttributeInitialize(jmRevision, sdkRevision, attr,
 *       jobChainEntry, sizeJobDescriptor, maxGrabbedJob, priorityTable,
 *       maxContention, [stack: autoRequestSpuCount, tag1, tag2,
 *       isFixedMemAlloc, maxSizeJobDescriptor, initialRequestSpuCount]) */
s32 _cellSpursJobChainAttributeInitialize(u32 jmRevision, u32 sdkRevision, u64 attr_ea,
                                          u64 entry_ea, u32 sizeJobDescriptor,
                                          u32 maxGrabbedJob, u64 prio_ea, u32 maxContention)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + JCATTR_REVISION,   jmRevision);
    vm_write32((u32)attr_ea + JCATTR_SDKVERSION, sdkRevision);
    vm_write32((u32)attr_ea + JCATTR_ENTRY,      (u32)entry_ea);
    vm_write32((u32)attr_ea + JCATTR_SIZE_DESC,
               ((sizeJobDescriptor & 0xFFFFu) << 16) | (maxGrabbedJob & 0xFFFFu));
    for (int i = 0; i < 8; i++)
        *(vm_base + (u32)attr_ea + JCATTR_PRIORITY + i) =
            prio_ea ? *(vm_base + (u32)prio_ea + i) : 0;
    vm_write32((u32)attr_ea + JCATTR_MAX_CONT, maxContention);
    /* args 9+ (autoReadyCount, tag1, tag2, isFixedMemAlloc, maxSizeJobDescriptor,
     * initSpuCount) are on the guest stack, beyond the 8-GPR HLE adapter -- defaults. */
    vm_write32((u32)attr_ea + JCATTR_AUTO_RDY,   0);
    vm_write32((u32)attr_ea + JCATTR_TAG1,       0);
    vm_write32((u32)attr_ea + JCATTR_TAG2,       0);
    vm_write32((u32)attr_ea + JCATTR_FIXED_MEM,  0);
    vm_write32((u32)attr_ea + JCATTR_MAX_SIZE_D, 0);
    vm_write32((u32)attr_ea + JCATTR_INIT_SPU,   0);
    vm_write32((u32)attr_ea + JCATTR_NAME,       0);
    printf("[cellSpurs] _JobChainAttributeInitialize(attr=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u maxCont=%u)\n",
           (u32)attr_ea, (u32)entry_ea, sizeJobDescriptor, maxGrabbedJob, maxContention);
    return CELL_OK;
}

s32 cellSpursJobChainAttributeSetName(u64 attr_ea, u64 name_ea)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + JCATTR_NAME, (u32)name_ea);
    printf("[cellSpurs] JobChainAttributeSetName(attr=0x%08X, \"%s\")\n",
           (u32)attr_ea, name_ea ? (const char*)(vm_base + (u32)name_ea) : "-");
    return CELL_OK;
}

/* Register (or re-register) a job chain handle. Shared by both Create forms.
 * max_cont and the instance's SPU count bound how many of the chain's jobs may
 * run at once when SPURS_JC_PARALLEL is set (see jc_parallel). */
static s32 jc_register(u32 spurs_ea, u32 jc_ea, u32 entry_ea, u16 size_desc,
                       u16 max_grab, u32 max_cont, const char* who)
{
    const struct SpursInst* si = spurs_ea ? spurs_inst_find(spurs_ea) : NULL;
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (!s_jobchains[i].jc_ea || s_jobchains[i].jc_ea == jc_ea) {
            s_jobchains[i].jc_ea     = jc_ea;
            s_jobchains[i].entry_ea  = entry_ea;
            s_jobchains[i].size_desc = size_desc;
            s_jobchains[i].max_grab  = max_grab;
            s_jobchains[i].max_cont  = max_cont;
            s_jobchains[i].nspus     = (si && si->nspus) ? si->nspus : CELL_SPURS_MAX_SPU;
            s_jobchains[i].run_count = 0;
            /* A new chain starts at its entry. The Simpsons Arcade Game creates
             * its chain again every frame, and each one must run from the top. */
            s_jobchains[i].pc         = entry_ea;
            s_jobchains[i].appended   = 0;
            s_jobchains[i].ret_pc     = 0;
            s_jobchains[i].halt_cmd   = 0;
            s_jobchains[i].halted     = 0;
            s_jobchains[i].kicked     = 0;
            s_jobchains[i].from_entry = 0;
            s_jobchains[i].spu_mask  = 0;
            s_jobchains[i].stand_in  = 0;
            return CELL_OK;
        }
    }
    printf("[cellSpurs] %s: registry full\n", who);
    return CELL_OK;
}

/* The priority table (priorityTable[8] of cellSpursCreateJobChain and of
 * CellSpursJobChainAttribute, one byte per SPU of the instance) is the
 * workload's priority on each SPU; the SPURS kernel only picks a workload on
 * an SPU where that priority is non-zero. Titles key per-SPU resources on the SPU number
 * a job reads (cellSpursGetCurrentSpuId): Red Dead Redemption gives its Edge
 * chain 00 06 06 06 00 00 00 00 and sets up an output ring for SPUs 1-3 only,
 * so a job that says it is on SPU 0 finds a ring of size 0. Remember which
 * SPUs the table allows. */
static void jc_set_priority(u32 jc_ea, u32 prio_ea)
{
    if (!prio_ea || prio_ea >= 0x10000000u) return;   /* same bound as the entry dumps */
    u8 mask = 0;
    for (int i = 0; i < 8; i++)
        if (*(vm_base + prio_ea + (u32)i)) mask |= (u8)(1u << i);
    for (int i = 0; i < MAX_JOBCHAINS; i++)
        if (s_jobchains[i].jc_ea == jc_ea) { s_jobchains[i].spu_mask = mask; return; }
}

/* The SPU number the chain's jobs see: the lowest one its priority table
 * allows, or SPU 0 when it has no table (or an all-zero one). */
static u32 jc_spu_for(int slot)
{
    const u8 mask = s_jobchains[slot].spu_mask;
    for (u32 n = 0; n < 8; n++)
        if (mask & (1u << n)) return n;
    return 0;
}

s32 cellSpursCreateJobChainWithAttribute(u64 spurs_ea, u64 jc_ea, u64 attr_ea)
{
    if (!spurs_ea || !jc_ea || !attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    u32 entry   = vm_read32((u32)attr_ea + JCATTR_ENTRY);
    u32 sd_mg   = vm_read32((u32)attr_ea + JCATTR_SIZE_DESC);
    u32 name_ea = vm_read32((u32)attr_ea + JCATTR_NAME);

    {   /* Layout ground truth (same rationale as AddWorkloadWA). */
        static int _n = 0;
        if (_n < 3) {
            printf("[cellSpurs] CreateJobChainWA jc=0x%08X attr=0x%08X raw:", (u32)jc_ea, (u32)attr_ea);
            for (int o = 0; o < 0x40; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32((u32)attr_ea + o));
            }
            printf("\n");
            if (entry && entry < 0x10000000u) jc_dump_commands("CreateJobChainWA", entry, 16);
        } else if (_n == 3) {
            printf("[cellSpurs] CreateJobChainWA raw dumps suppressed from here\n");
        }
        _n++;
    }
    printf("[cellSpurs] CreateJobChainWithAttribute(jc=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u name=\"%s\")\n",
           (u32)jc_ea, entry, sd_mg >> 16, sd_mg & 0xFFFFu,
           name_ea ? (const char*)(vm_base + name_ea) : "-");

    s32 rc = jc_register((u32)spurs_ea, (u32)jc_ea, entry, (u16)(sd_mg >> 16),
                         (u16)(sd_mg & 0xFFFFu), vm_read32((u32)attr_ea + JCATTR_MAX_CONT),
                         "CreateJobChainWithAttribute");
    jc_set_priority((u32)jc_ea, (u32)attr_ea + JCATTR_PRIORITY);
    return rc;
}

/* cellSpursCreateJobChain -- the no-attribute form, and the one the WWS job
 * manager's own wrapper calls. Same registration, with the fields passed
 * directly instead of read back out of a CellSpursJobChainAttribute:
 *
 *   cellSpursCreateJobChain(CellSpurs*, CellSpursJobChain*, const u64* entry,
 *                           u16 sizeJobDescriptor, u16 maxGrabbedJob,
 *                           const u8 priorityTable[8], u32 maxContention,
 *                           bool autoRequestSpuCount, u32 tag1, u32 tag2)
 *
 * tag1/tag2 are guest-stack args, past the 8-GPR HLE adapter; nothing here
 * needs them. Without this entry point the chain is never registered at all,
 * so the later kick finds "UNKNOWN chain (no Create seen)" and returns
 * CELL_OK having walked nothing -- and the title waits forever on SPU work
 * that was never started. Gran Turismo 5 Prologue parks its whole boot there. */
s32 cellSpursCreateJobChain(u64 spurs_ea, u64 jc_ea, u64 entry_ea,
                            u32 sizeJobDescriptor, u32 maxGrabbedJob,
                            u64 prio_ea, u32 maxContention,
                            u32 autoRequestSpuCount)
{
    if (!jc_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 3)) {
        printf("[cellSpurs] CreateJobChain(jc=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u "
               "maxCont=%u autoReq=%u)\n",
               (u32)jc_ea, (u32)entry_ea, sizeJobDescriptor, maxGrabbedJob,
               maxContention, autoRequestSpuCount);
        if (entry_ea && (u32)entry_ea < 0x10000000u)
            jc_dump_commands("CreateJobChain", (u32)entry_ea, 16);
    }
    s32 rc = jc_register((u32)spurs_ea, (u32)jc_ea, (u32)entry_ea, (u16)sizeJobDescriptor,
                         (u16)maxGrabbedJob, maxContention, "CreateJobChain");
    jc_set_priority((u32)jc_ea, (u32)prio_ea);
    return rc;
}

/* ---------------------------------------------------------------------------
 * Job-chain execution
 *
 * A job chain is a u64 command stream (SDK cell/spurs/job_commands.h): the low
 * 3 bits select the opcode, and a nonzero word whose low 3 bits are 0 IS a job
 * pointer. The real jobchain policy module walks this on an SPU, fetching each
 * CellSpursJobHeader and running its binary.
 *
 * LBP's draw pipeline is built on this -- the jobs emit the GCM commands. With
 * the chain unimplemented the FIFO starves, the RSX `ref` fence stops advancing
 * and the game spins on it forever (the boot hang: ref frozen at 0x2B3 while
 * the chain sat un-run).
 *
 * We walk the stream on a host thread (one per chain; the real thing is async
 * on SPUs, so RunJobChain must not block the PPU) and push each job binary
 * through the same fingerprint -> lifted-SPU dispatch that already runs this
 * title's workload images.
 * -----------------------------------------------------------------------*/
enum {                              /* CellSpursJobHeader (48 B) */
    JH_EA_BINARY     = 0x00,        /* be u64: job binary EA (low 3 bits = flags) */
    JH_SIZE_BINARY   = 0x08,        /* be u16: binary size >> 4                   */
    JH_JOB_TYPE      = 0x2C,        /* u8                                         */
    JH_SIZE          = 0x30,
};

/* Returns 1 when the walker has to report the job to the PPU: see jc_signal_done. */
static int jc_run_one_job(u32 job_ea, int idx, u32 size_desc)
{
    u64 ea_bin_raw = vm_read64(job_ea + JH_EA_BINARY);
    u32 ea_bin     = (u32)(ea_bin_raw & ~7ull);          /* low 3 bits = flags */
    u32 size_bin   = ((vm_read32(job_ea + JH_SIZE_BINARY) >> 16) & 0xFFFFu) << 4;
    u8  job_type   = *(vm_base + job_ea + JH_JOB_TYPE);

    { static int _n = 0;
      if (_n < 8) {
          printf("[cellSpurs]   job[%d] @0x%08X eaBinary=0x%08X size=%u type=0x%02X hdr:",
                 idx, job_ea, ea_bin, size_bin, job_type);
          for (int o = 0; o < JH_SIZE; o += 4) {
              if ((o & 15) == 0) printf("\n      +%02X:", o);
              printf(" %08X", vm_read32(job_ea + o));
          }
          printf("\n");
      }
      _n++; }

    if (!ea_bin || !size_bin || ea_bin >= 0x10000000u) {
        static int _b = 0;
        if (PS3_LOG_FIRST(_b, 4))
            printf("[cellSpurs]   job[%d]: implausible binary (ea=0x%08X size=%u) -- skipped\n",
                   idx, ea_bin, size_bin);
        return 1;
    }
    /* A jobchain job is NOT a SPURS task: Sony's jm2 stages the whole working
     * set in local store and enters the job's CRT with r3 = CellSpursJobContext2*
     * and r4 = the job descriptor, both LS pointers. Dispatching it on the task
     * ABI (arg EA in r3) left it reading a zeroed context and parking with no
     * DMA traffic at all. spu_workload_dispatch_job reproduces jm2's staging.
     * Synchronous by design: a job runs to completion, and the chain's own
     * NEXT/CALL/RET commands are what order them. */
    return !spu_workload_dispatch_job(vm_base + ea_bin, size_bin, job_ea, size_desc);
}

/* Walk one chain's command stream. Bounded: a malformed or self-looping stream
 * must not spin a host thread forever. */
/* ---------------------------------------------------------------------------
 * Job guards
 *
 * A job chain can begin with a GUARD command (op 7, ext 7|(1<<3)), whose EA is
 * the CellSpursJobGuard. The chain BLOCKS there until the guard's notify count
 * reaches zero; the PPU releases it with cellSpursJobGuardNotify once the job's
 * parameters are ready. With autoReset the count is restored afterwards, so a
 * looping chain waits again on the next pass.
 *
 * These were unimplemented, and the walker fell through the GUARD command into
 * the default (ignore) case. Tokyo Jungle's "soc-job" chain is
 *
 *     [0] GUARD 0x02932C00      [1] JOB 0x02932D00
 *     [2] SYNC                  [3] NEXT -> [0]        (a loop)
 *
 * so the job ran immediately, on the first pass, against a parameter block the
 * game had not filled in yet -- 0x02937580 read back as all zeroes -- and the
 * SPU went on to compute a wild DMA address from it. Honouring the guard is
 * what makes "run this job when I say so" mean anything.
 * -----------------------------------------------------------------------*/

#define MAX_JOBGUARDS 32
static struct {
    u32 ea;          /* guest CellSpursJobGuard address (128-byte aligned) */
    u32 count;       /* notifications still outstanding                    */
    u32 reset;       /* value to restore when autoReset is set             */
    u32 pending;     /* notifications received, not yet consumed        */
    u32 auto_reset;
    int active;
} s_jobguards[MAX_JOBGUARDS];

static int jg_find(u32 ea)
{
    for (int i = 0; i < MAX_JOBGUARDS; i++)
        if (s_jobguards[i].active && s_jobguards[i].ea == ea) return i;
    return -1;
}

/* cellSpursJobGuardInitialize(CellSpursJobChain* jobChain,
 *                             CellSpursJobGuard* jobGuard,
 *                             u32 notifyCount, u8 requestSpuCount, u8 autoReset)
 * Argument order confirmed against the guest: r3 is the chain (0x02932A80,
 * the handle CreateJobChainWithAttribute registered) and r4 is the guard
 * (0x02932C00, the EA the chain's GUARD command carries). */
s32 cellSpursJobGuardInitialize(u64 jc_ea, u64 guard_ea, u32 notify_count,
                                u32 request_spu_count, u32 auto_reset)
{
    (void)jc_ea; (void)request_spu_count;
    u32 ea = (u32)guard_ea;
    if (!ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    int i = jg_find(ea);
    if (i < 0)
        for (i = 0; i < MAX_JOBGUARDS; i++) if (!s_jobguards[i].active) break;
    if (i >= MAX_JOBGUARDS) return CELL_SPURS_TASK_ERROR_AGAIN;

    s_jobguards[i].ea         = ea;
    s_jobguards[i].count      = notify_count;
    s_jobguards[i].reset      = notify_count;
    s_jobguards[i].pending    = 0;
    s_jobguards[i].auto_reset = auto_reset;
    s_jobguards[i].active     = 1;

    /* Mirror the count into guest memory. The SPU side reads the guard on
     * hardware; keeping the two consistent costs nothing and makes a guest-side
     * peek meaningful. */
    vm_write32(ea, notify_count);

    printf("[cellSpurs] JobGuardInitialize(guard=0x%08X chain=0x%08X notify=%u "
           "autoReset=%u)\n", ea, (u32)jc_ea, notify_count, auto_reset);
    return CELL_OK;
}

/* cellSpursJobGuardNotify(CellSpursJobGuard* jobGuard) -- one argument. */
s32 cellSpursJobGuardNotify(u64 guard_ea)
{
    u32 ea = (u32)guard_ea;
    int i = jg_find(ea);
    if (i < 0) {
        printf("[cellSpurs] JobGuardNotify(0x%08X) -- unknown guard\n", ea);
        return CELL_SPURS_TASK_ERROR_INVAL;
    }
    /* Count notifications as CREDITS rather than decrementing to a floor of
     * zero. The guard used to reload its count at the moment the walker
     * OBSERVED zero, which threw away any notify that arrived while the job
     * was still running -- the title notified 6 times and the chain completed
     * 2 laps, so the thread waiting on the other 4 completions never woke.
     *
     * Atomic: notifies arrive from any PPU thread, and from jobs running on
     * other host threads, while the walker consumes credits in jg_wait. A plain
     * increment racing either of them loses a credit, and the chain then waits
     * forever for a notify the title already sent. */
    const u32 pend = __atomic_add_fetch(&s_jobguards[i].pending, 1u, __ATOMIC_ACQ_REL);
    { u32 remaining = (pend >= s_jobguards[i].reset)
                    ? 0u : s_jobguards[i].reset - pend;
      s_jobguards[i].count = remaining;
      vm_write32(ea, remaining); }
    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 8))
          printf("[cellSpurs] JobGuardNotify(0x%08X) -> %u remaining\n",
                 ea, s_jobguards[i].count); }
    return CELL_OK;
}

/* cellSpursJobGuardReset(CellSpursJobGuard*) -- restore the initial count. */
s32 cellSpursJobGuardReset(u64 guard_ea)
{
    u32 ea = (u32)guard_ea;
    int i = jg_find(ea);
    if (i < 0) return CELL_SPURS_TASK_ERROR_INVAL;
    s_jobguards[i].count = s_jobguards[i].reset;
    vm_write32(ea, s_jobguards[i].count);
    return CELL_OK;
}

/* Wait for a guard to be released. Returns 1 if it opened, 0 on timeout (the
 * chain then gives up this pass rather than spinning the walker thread
 * forever). An unknown guard opens immediately -- a chain guarded by something
 * we never saw initialised must not deadlock the walker. */
static int jg_wait(u32 ea)
{
    int i = jg_find(ea);
    if (i < 0) return 1;
    for (int spin = 0; spin < 20000; spin++) {     /* ~20 s at 1 ms */
        u32 pend = __atomic_load_n(&s_jobguards[i].pending, __ATOMIC_ACQUIRE);
        const u32 need = s_jobguards[i].reset;
        if (pend >= need) {
            /* Consume exactly one release worth of credits, so notifies that
             * arrived during the previous lap still count. A notify can land
             * between the load and the store, so the subtraction is a CAS. */
            if (!__atomic_compare_exchange_n(&s_jobguards[i].pending, &pend, pend - need,
                                             0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                spin--;
                continue;
            }
            if (!s_jobguards[i].auto_reset) s_jobguards[i].reset = 0;
            s_jobguards[i].count = s_jobguards[i].reset;
            vm_write32(ea, s_jobguards[i].count);
            return 1;
        }
#ifdef _WIN32
        Sleep(1);
#else
        usleep(1000);
#endif
    }
    printf("[cellSpurs] guard 0x%08X still closed after 20 s -- chain gives up\n", ea);
    return 0;
}

/* Tell the application a lap of chain work is done.
 *
 * Timing is the whole point here. The obvious place is after the walk
 * FINISHES, but a guarded chain never finishes: it loops back to its GUARD and
 * blocks for the next notify. Tokyo Jungle notifies the guard, then waits on
 * this queue, and would only notify again after the event arrives -- so
 * signalling at walker exit deadlocks both sides. Signal when the WORK
 * completes: at END, and on reaching a guard with jobs run this lap. */
/* __declspec(thread) for MSVC only: MinGW GCC ignores it, which would make
 * these process-wide. spurs_job.c and cellSpurs.c must agree. */
#if defined(_MSC_VER)
#  define SPURS_JOB_TLS __declspec(thread)
#else
#  define SPURS_JOB_TLS __thread
#endif
extern SPURS_JOB_TLS uint32_t g_spurs_job_mbox, g_spurs_job_mbox_intr, g_spurs_job_cmd;
extern SPURS_JOB_TLS int g_spurs_job_mbox_valid;

/* SPURS_EVENT_D3=<n>: probe. The value a job query returns to the PPU is read
 * from the completion event's data3 field (the guest stores r7 at sp+0xB8 and
 * reads the count back from sp+0xBC). This lets that be confirmed by observing
 * the returned count change, without having to guess the real value first. */
static int d3_probe_valid = 0;
static u64 spurs_event_data3_probe(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("SPURS_EVENT_D3");
                 d3_probe_valid = e ? 1 : 0; v = e ? atoi(e) : 0; }
    return (u64)(unsigned)v;
}

/* Report a job to the PPU in its place.
 *
 * The job manager sends no event when a job ends: what the PPU waits for is the
 * job's own send_event/throw_event, which spu_deliver_user_event routes to the
 * attached queue. So this speaks only for a job that could not -- its code is
 * not lifted, or its event reached no queue (jc_run_one_job) -- and for the end
 * of a chain that has such jobs. On top of a job's own event it does harm: Wwise
 * (Tornado Outbreak) takes one event per lap as "the jobs are done" and refills
 * their descriptors, so two extra ones had it overwrite jobs still running, and
 * in Tokyo Jungle's one-entry queue it took the place of the job's answer. */
static void jc_signal_done(u32 jc_ea, int job_index)
{
    /* Carry the job's mailbox answer in the completion event. On hardware the
     * SPU's outbound/interrupt mailbox is what the SPURS event delivers; a
     * synthetic payload means the caller reads back zero for whatever it
     * asked. Keep the chain EA in data1 for anything that used it.
     *
     * data2 is WHICH job finished: the PPU side of a job chain counts on it.
     * GT5P's audio service does
     *     do { JobGuardNotify; receive(q); i = data2; run_callback(i); }
     *     while (i + 1 < queued);
     * so a data2 pinned at 0 never ends that loop -- with the chain's lwmutex
     * held, which blocks the main thread's teardown behind it. A chain-level
     * signal (job_index < 0) sends 0. */
    u64 d2 = (u64)(unsigned)(job_index < 0 ? 0 : job_index);
    u64 mbox = 0, d3 = 0;
    (void)spurs_event_data3_probe();   /* prime d3_probe_valid */
    /* A PPU-side query submits a job and reads the reply out of the completion
     * event's data3 (the guest stores r7 at sp+0xB8 and reads the value back
     * from sp+0xBC, the low half). Tokyo Jungle asks each DSP module for its
     * input and output bus count this way -- commands 0x105 and 0x106 -- and
     * the SPU answers both in its outbound mailbox. We computed that mailbox
     * and then dropped it, pushing 0, so every module registered with a bus
     * count of 0 and the bus setup rejected the first bus it was asked for
     * ("sgxbus.c: out of range bus"): the check errors when count < requested,
     * and 0 < 1.
     *
     * Only the two count queries are forwarded. Neighbouring commands
     * (0x102/0x103/0x104) reply with LS ADDRESSES rather than counts, and
     * func_00201D38 stores each reply into module+0x1C/+0x20/+0x24. The
     * mailbox never goes in data2, which is the job index above: a mailbox
     * value there would end the consumer's wait early. */
    enum { SGX_Q_IN_BUSES = 0x105, SGX_Q_OUT_BUSES = 0x106 };
    const int answers_a_count = (g_spurs_job_cmd == SGX_Q_IN_BUSES ||
                                 g_spurs_job_cmd == SGX_Q_OUT_BUSES);
    if (g_spurs_job_mbox_valid) {
        mbox = g_spurs_job_mbox;
        d3 = g_spurs_job_mbox_intr; (void)d3;
        g_spurs_job_mbox_valid = 0;
    }
    for (int i = 0; i < s_spurs_event_queue_n; i++) {
        int rc = sys_event_queue_push_by_id(s_spurs_event_queue[i],
                                            SPURS_EVENT_PORT, jc_ea, d2,
                                            d3_probe_valid
                                                ? spurs_event_data3_probe()
                                                : (answers_a_count ? mbox : 0));
        static int n = 0;
        if (PS3_LOG_FIRST(n, 8))
            printf("[cellSpurs] chain 0x%08X job %d done -> event queue %u "
                   "(data2=%llu rc=%d)\n",
                   jc_ea, job_index, s_spurs_event_queue[i],
                   (unsigned long long)d2, rc);
    }
}

/* A job has finished. announce (from jc_run_one_job): the PPU has not heard of it. */
static void jc_job_done(int slot, u32 jc_ea, int job_index, int announce)
{
    if (!announce) { g_spurs_job_mbox_valid = 0; return; }
    _InterlockedExchange(&s_jobchains[slot].stand_in, 1);
    jc_signal_done(jc_ea, job_index);
}

/* Where a walk stopped. halted: on an END/RET/ABORT word (cmd), which the next
 * walk reads again; otherwise parked on a closed guard or an idle stretch. */
static void jc_stop(int slot, u32 pc, u32 ret_pc, int halted, u64 cmd)
{
    s_jobchains[slot].pc       = pc;
    s_jobchains[slot].ret_pc   = ret_pc;
    s_jobchains[slot].halted   = halted;
    s_jobchains[slot].halt_cmd = cmd;
}

/* ---------------------------------------------------------------------------
 * Jobs of one chain in parallel (opt-in: SPURS_JC_PARALLEL=1)
 *
 * maxContention is the most SPUs that may work on a chain at once
 * (cell/spurs/job_chain.h): on hardware each SPU the chain is admitted to takes
 * the next JOB command, so jobs that no synchronising command separates
 * overlap, and SYNC/LWSYNC (cell/spurs/job_commands.h) are where the stream
 * waits for the jobs before it. jc_execute below runs every job on the walker
 * thread, one after another: a correct schedule, but a serial one.
 *
 * With SPURS_JC_PARALLEL=1 the walker hands JOB commands to a pool of host
 * threads instead, at most min(maxContention, nSpus, the SPUs its priority
 * table allows -- jc_parallel) of one chain's jobs at a time, and drains them -- waits until all have finished -- at SYNC/LWSYNC,
 * FLUSH, GUARD and wherever the walk stops. Draining at FLUSH is more than SYNC
 * requires; it keeps that command ordered exactly as the serial walk orders it.
 *
 * Each job claims a free SPU number for cellSpursGetCurrentSpuId (titles key
 * per-SPU resources on it, see g_spurs_job_spu_num in spurs_job.c), from the
 * numbers the chain's priority table allows, as the serial walk does
 * (jc_spu_for): a title that sets up a per-SPU ring only for those SPUs must
 * never see a job on another. The thread that ran a job pushes its completion
 * event, so the job's mailbox answer stays paired with its own event. Unset,
 * nothing here runs.
 *
 * Order. On hardware each SPU takes the chain's next JOB command in turn (the
 * chain's grab pointer only moves forward) and runs its jobs one by one, so a
 * job is never handed out before the jobs ahead of it, and per-SPU resources
 * keyed on the SPU number -- an Edge output ring and its RSX label per SPU --
 * are allocated in the order the jobs appear in the chain. Host threads that
 * took the jobs in order can still reach jc_claim_spu out of order, so a job
 * waits for its turn (claim_next) before it claims. Completions are announced
 * in chain order too (done_next): data2 is the job index, and a consumer that
 * reads it as "done up to here" must not hear of job k+1 while job k is still
 * writing. A job releases its SPU before that wait. Both tickets go back to
 * 0 at the start of each walk, when no job of the chain is in flight.
 * -----------------------------------------------------------------------*/
#define JC_POOL  CELL_SPURS_MAX_SPU
#define JC_QUEUE 256u   /* power of two, >= MAX_JOBCHAINS * JC_POOL jobs in flight */

typedef struct { u32 jc_ea, job_ea, size_desc; int idx, slot, quiet; } jc_work;
static SRWLOCK            s_jcq_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_jcq_work = CONDITION_VARIABLE_INIT;
static CONDITION_VARIABLE s_jcq_done = CONDITION_VARIABLE_INIT;
static jc_work  s_jcq[JC_QUEUE];
static unsigned s_jcq_head, s_jcq_tail;
static int      s_jcq_started, s_jcq_threads;
static SRWLOCK            s_jc_spu_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_jc_spu_cv   = CONDITION_VARIABLE_INIT;
static u32      s_jc_spu_busy;   /* bit n: SPU number n is held by a running job (s_jc_spu_lock) */

extern void spurs_job_set_spu_num(uint32_t n);
extern void spurs_job_set_ls_handle(uint32_t handle);

/* The SPU numbers a job of this chain may run as: the ones its priority table
 * allows (jc_set_priority), below the instance's SPU count. A chain with no
 * table, or one that allows none of those SPUs, may use any of them. */
static u32 jc_spu_pool(int slot)
{
    u32 nspus = s_jobchains[slot].nspus;
    if (!nspus || nspus > JC_POOL) nspus = JC_POOL;
    const u32 below = (1u << nspus) - 1u;
    const u32 allowed = (u32)s_jobchains[slot].spu_mask & below;
    return allowed ? allowed : below;
}

/* Jobs of this chain that may run at once: 1 is the serial walk. On hardware
 * the chain is admitted only to the SPUs its priority table allows, so at most
 * that many of its jobs overlap. */
static u32 jc_parallel(int slot)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char* e = getenv("SPURS_JC_PARALLEL");
        s_on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!s_on) return 1;
    u32 n = s_jobchains[slot].max_cont;
    if (n > s_jobchains[slot].nspus) n = s_jobchains[slot].nspus;
    if (n > JC_POOL) n = JC_POOL;
    u32 pool = 0;
    for (u32 m = jc_spu_pool(slot); m; m &= m - 1u) pool++;
    if (n > pool) n = pool;
    return n ? n : 1;
}

/* Claim the lowest free SPU number of the chain's pool (jc_spu_pool) for job
 * idx of the chain in slot, once the jobs before it have claimed theirs. When
 * every number of the pool is held -- jobs of several chains share the
 * instance's SPUs -- sleep until a job releases one: a job thread that spun
 * here instead kept a host core busy for as long as the jobs holding the SPUs
 * ran. */
static u32 jc_claim_spu(int slot, int idx)
{
    const u32 pool = jc_spu_pool(slot);
    AcquireSRWLockExclusive(&s_jc_spu_lock);
    u32 n;
    for (;;) {
        if (s_jobchains[slot].claim_next >= idx) {         /* this job's turn */
            for (n = 0; n < JC_POOL && (!(pool & (1u << n)) || (s_jc_spu_busy & (1u << n))); n++) {}
            if (n < JC_POOL) break;
        }
        SleepConditionVariableSRW(&s_jc_spu_cv, &s_jc_spu_lock, INFINITE, 0);
    }
    s_jc_spu_busy |= 1u << n;
    if (s_jobchains[slot].claim_next <= idx)
        s_jobchains[slot].claim_next = idx + 1;            /* the next job's turn */
    ReleaseSRWLockExclusive(&s_jc_spu_lock);
    WakeAllConditionVariable(&s_jc_spu_cv);
    return n;
}

/* Wake every waiter: they may be bounded by different SPU counts, so the one
 * a single wake picked might not be able to use n. */
static void jc_release_spu(u32 n)
{
    AcquireSRWLockExclusive(&s_jc_spu_lock);
    s_jc_spu_busy &= ~(1u << n);
    ReleaseSRWLockExclusive(&s_jc_spu_lock);
    WakeAllConditionVariable(&s_jc_spu_cv);
}

/* jc_job_done for job idx of the chain in slot, once every job before it has been. */
static void jc_signal_done_in_order(int slot, u32 jc_ea, int idx, int announce)
{
    AcquireSRWLockExclusive(&s_jc_spu_lock);
    while (s_jobchains[slot].done_next < idx)
        SleepConditionVariableSRW(&s_jc_spu_cv, &s_jc_spu_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&s_jc_spu_lock);
    jc_job_done(slot, jc_ea, idx, announce);
    AcquireSRWLockExclusive(&s_jc_spu_lock);
    if (s_jobchains[slot].done_next <= idx) s_jobchains[slot].done_next = idx + 1;
    ReleaseSRWLockExclusive(&s_jc_spu_lock);
    WakeAllConditionVariable(&s_jc_spu_cv);
}

/* A new walk of the chain in slot: its jobs count from 0 again. */
static void jc_order_reset(int slot)
{
    AcquireSRWLockExclusive(&s_jc_spu_lock);
    s_jobchains[slot].claim_next = 0;
    s_jobchains[slot].done_next  = 0;
    ReleaseSRWLockExclusive(&s_jc_spu_lock);
}

static DWORD WINAPI jc_worker(LPVOID p)
{
    ps3_thread_name("spurs jcw %d", (int)(intptr_t)p);
    for (;;) {
        AcquireSRWLockExclusive(&s_jcq_lock);
        while (s_jcq_head == s_jcq_tail)
            SleepConditionVariableSRW(&s_jcq_work, &s_jcq_lock, INFINITE, 0);
        const jc_work w = s_jcq[s_jcq_head++ & (JC_QUEUE - 1u)];
        ReleaseSRWLockExclusive(&s_jcq_lock);

        const u32 spu = jc_claim_spu(w.slot, w.idx);
        spurs_job_set_spu_num(spu);
        spurs_job_set_ls_handle(w.jc_ea);
        const int announce = jc_run_one_job(w.job_ea, w.idx, w.size_desc) && !w.quiet;
        jc_release_spu(spu);
        jc_signal_done_in_order(w.slot, w.jc_ea, w.idx, announce);

        AcquireSRWLockExclusive(&s_jcq_lock);
        s_jobchains[w.slot].inflight--;
        ReleaseSRWLockExclusive(&s_jcq_lock);
        WakeAllConditionVariable(&s_jcq_done);
    }
    return 0;
}

/* Queue one JOB, after waiting for a free place within the chain's contention.
 * Returns 0 when there are no job threads; the caller then runs it itself. */
static int jc_submit(int slot, u32 job_ea, u32 size_desc, int idx, int quiet, u32 par)
{
    if (!__atomic_exchange_n(&s_jcq_started, 1, __ATOMIC_ACQ_REL)) {
        int n = 0;
        for (int i = 0; i < JC_POOL; i++) {
            HANDLE th = CreateThread(NULL, 1u << 20, jc_worker, (LPVOID)(intptr_t)i, 0, NULL);
            if (th) { CloseHandle(th); n++; }
        }
        __atomic_store_n(&s_jcq_threads, n, __ATOMIC_RELEASE);
        printf("[cellSpurs] SPURS_JC_PARALLEL: %d job threads\n", n);
    }
    if (!__atomic_load_n(&s_jcq_threads, __ATOMIC_ACQUIRE)) return 0;

    AcquireSRWLockExclusive(&s_jcq_lock);
    while (s_jobchains[slot].inflight >= (long)par)
        SleepConditionVariableSRW(&s_jcq_done, &s_jcq_lock, INFINITE, 0);
    s_jobchains[slot].inflight++;
    jc_work w;
    w.jc_ea = s_jobchains[slot].jc_ea; w.job_ea = job_ea;
    w.size_desc = size_desc;
    w.idx = idx; w.slot = slot; w.quiet = quiet;
    s_jcq[s_jcq_tail++ & (JC_QUEUE - 1u)] = w;
    ReleaseSRWLockExclusive(&s_jcq_lock);
    WakeConditionVariable(&s_jcq_work);
    return 1;
}

/* Wait until every job this chain handed out has finished. */
static void jc_drain(int slot)
{
    AcquireSRWLockExclusive(&s_jcq_lock);
    while (s_jobchains[slot].inflight)
        SleepConditionVariableSRW(&s_jcq_done, &s_jcq_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&s_jcq_lock);
}

/* Walk a chain's command stream from where it stands, and leave it on the
 * command it stopped at: the job manager keeps a chain's program counter
 * between runs, and a Run carries on from it rather than starting over.
 *
 * That is how a title appends work to a running chain. PlayStation All-Stars
 * Battle Royale pads each new command list with END, links it in by
 * overwriting the END the chain stopped on with a NEXT to it, and Runs the
 * chain again, every frame. Starting each walk at the entry re-ran every job
 * it had ever queued (2, 4, 6 ... 284 jobs a walk) until a walk outlasted a
 * frame -- and then the Run for the next list was coalesced into a walk that
 * had already read its END (see jc_thread), the list never ran, and the
 * render thread waited for those jobs' results forever. */
static void jc_execute(int slot)
{
    const u32 jc_ea = s_jobchains[slot].jc_ea, size_desc = s_jobchains[slot].size_desc;
    const u32 par = jc_parallel(slot);
    if (par > 1) jc_order_reset(slot);   /* nothing of this chain is in flight */
    u32 pc = s_jobchains[slot].pc, ret_pc = s_jobchains[slot].ret_pc;
    u32 idle_pc = pc;    /* the first command since the last job */
    int jobs = 0;
    /* Bound IDLE steps, not total steps. A SPURS job chain is frequently a
     * SERVICE LOOP -- guard, job, sync, next, repeat -- and is meant to run for
     * the lifetime of the subsystem. A flat cap on total commands therefore
     * kills a perfectly healthy chain: Tokyo Jungle's audio chain hit it after
     * 1332 jobs and its sound pipeline simply stopped. What actually indicates
     * a malformed chain is spinning through commands WITHOUT running a job, so
     * count that instead and reset it whenever real work happens. */
    int idle = 0;
    u32 ahead_pc = 0;    /* the command behind a job, fetched before the job ran */
    u64 ahead = 0;
    for (;; idle++) {
        if (idle > 4096) break;
        u64 cmd = pc == ahead_pc ? ahead : vm_read64(pc);
        ahead_pc = 0;
        u32 op  = (u32)(cmd & 7);
        u32 ext = (u32)(cmd & 127);

        if ((cmd != 0 && op == 0) || op == 6) {       /* JOB, JOBLIST */
            u32 job_ea = (u32)(cmd & ~7ull), njobs = 1, dsz = size_desc;
            if (op == 6) {
                /* Many jobs as one command: { u32 numJobs, u32 sizeOfJob, u64
                 * eaJobList }, the descriptors sizeOfJob apart (64 bytes, or n*128 up
                 * to 1024). Tokyo Jungle queues a frame's 74 animation and 159 geometry
                 * jobs this way. Passed over without a word, they never ran, and the RSX
                 * waited in every frame at the self-jump a geometry job writes over
                 * (@LasVola found it, in their fork of that port).
                 * No stand-in speaks for a list's jobs: nobody waits for 159 events,
                 * and on a queue that belongs to another chain they would do harm. */
                const u32 list = job_ea;
                njobs = vm_read32(list); dsz = vm_read32(list + 4);
                job_ea = (u32)vm_read64(list + 8);
                if (njobs && dsz != 64 && (!dsz || dsz > 1024 || (dsz & 127))) {
                    static int n_bad = 0;
                    if (PS3_LOG_FIRST(n_bad, 4))
                        printf("[cellSpurs] chain 0x%08X: JOBLIST 0x%08X asks for %u jobs of %u "
                               "bytes -- skipped\n", jc_ea, list, njobs, dsz);
                    njobs = 0;
                }
                if (!njobs) { pc += 8; continue; }
            }
            idle = 0;                    /* real work: the chain is healthy */
            /* A job streamer works on a fetched piece of the list, so it holds the
             * next command before this job runs. Titles count on it: once a
             * round's last job has sent its event, Wwise refills that round's
             * list, and a walker that lost the CPU in between read a half
             * written job of the next round where its NEXT had been. */
            ahead_pc = pc + 8; ahead = vm_read64(ahead_pc);
            for (; njobs; njobs--, job_ea += dsz) {
                const int idx = jobs++;
                /* Under SPURS_JC_PARALLEL a job thread runs it and signals it. */
                if (par > 1 && jc_submit(slot, job_ea, dsz, idx, op == 6, par)) continue;
                spurs_job_set_ls_handle(jc_ea);
                const int announce = jc_run_one_job(job_ea, idx, dsz) && op != 6;
                /* Signal per JOB, not per lap. The application waits once for each
                 * unit of work it queued -- this title notified the guard 7 times
                 * and sat in event_queue_receive 30 times -- so batching the
                 * completion into one event per pass leaves it waiting for
                 * completions that, from its point of view, never arrive. */
                jc_job_done(slot, jc_ea, idx, announce);
            }
            pc += 8; idle_pc = pc; continue;
        }
        if (op == 1) { pc = (u32)(cmd & ~7ull); continue; }   /* RESET_PC */
        if (op == 3) { pc = (u32)(cmd & ~7ull); continue; }   /* NEXT     */
        if (op == 4) { ret_pc = pc + 8; pc = (u32)(cmd & ~7ull); continue; }  /* CALL */
        if (op == 7) {
            if (ext == (7 | (15 << 3))) {                     /* END */
                if (par > 1) jc_drain(slot);
                /* One a walk, so every frame for an appending title: the first
                 * few, then one in 4096. */
                { static unsigned n_end = 0;
                  if (++n_end <= 16 || (n_end & 4095) == 0)
                      printf("[cellSpurs] chain 0x%08X: END after %d job(s) (#%u)\n",
                             jc_ea, jobs, n_end); }
                if (jobs && s_jobchains[slot].stand_in) jc_signal_done(jc_ea, jobs - 1);
                jc_stop(slot, pc, ret_pc, 1, cmd);
                return;
            }
            if (ext == (7 | (14 << 3))) {                     /* RET */
                if (!ret_pc) {
                    if (par > 1) jc_drain(slot);
                    jc_stop(slot, pc, 0, 1, cmd);
                    return;
                }
                pc = ret_pc; ret_pc = 0; continue;
            }
            if (ext == (7 | (0 << 3))) {                      /* ABORT */
                printf("[cellSpurs] chain 0x%08X: ABORT\n", jc_ea);
                if (par > 1) jc_drain(slot);
                jc_stop(slot, pc, ret_pc, 1, cmd);
                return;
            }
        }
        if (op == 7 && ext == (7 | (1 << 3))) {           /* GUARD */
            u32 g_ea = (u32)(cmd & ~127ull);
            if (par > 1) jc_drain(slot);
            if (!jg_wait(g_ea)) {                        /* still closed */
                jc_stop(slot, pc, ret_pc, 0, 0);         /* wait here again */
                return;
            }
            pc += 8; continue;
        }
        /* NOP(0) / SYNC+LWSYNC(2) / FLUSH(5) / SET_LABEL. The serial walk has
         * nothing in flight at any of them; the parallel one waits for its jobs
         * at the ordering commands. */
        if (par > 1 && (op == 2 || op == 5)) jc_drain(slot);
        pc += 8;
    }
    if (par > 1) jc_drain(slot);
    jc_stop(slot, idle_pc, ret_pc, 0, 0);
    {
        static int _n_4096 = 0;
        if (PS3_LOG_FIRST(_n_4096, 8))
            printf("[cellSpurs] chain 0x%08X: 4096 commands with no job run after %d "
                   "job(s) -- malformed?\n",
                   jc_ea, jobs);
    }
}

/* One host thread walks a chain at a time (jc_start), and it takes up every
 * Run that lands while it walks. A Run that found the chain busy used to be
 * dropped on the assumption that the walk in progress would see the new
 * commands -- true until the walker has read the END it stops on: from there
 * to clearing `running`, a list linked over that END and Run was lost. So the
 * walker clears `kicked` before each pass and, after clearing `running`, walks
 * again if a Run arrived meanwhile (unless that Run already started a walker of
 * its own). A pass that finds the same END just stops again. */
static DWORD WINAPI jc_thread(LPVOID p)
{
    int slot = (int)(intptr_t)p;
    ps3_thread_name("spurs jc %d", slot);
    /* TIMING PROBE (SPURS_JC_DELAY=ms): the real jm2 chain walker is async and
     * picks up jobs as the PPU appends them + fills their descriptors. Our walk
     * is one-shot; if it reads descriptors before the PPU populates the I/O
     * (n_dma=0, empty ioBuffer), deferring the walk should let real I/O appear.
     * Confirms timing-vs-never before committing to the async rewrite. */
    { const char* d = getenv("SPURS_JC_DELAY");
      if (d && *d) Sleep((unsigned)atoi(d)); }
    /* The walk runs the chain's jobs on this thread: they see the SPU number
     * set here (spurs_job.c puts it at LS 0x1C8 for the job's crt). */
    { extern void spurs_job_set_spu_num(uint32_t n); spurs_job_set_spu_num(jc_spu_for(slot)); }
    for (int pass = 0;; pass++) {
        _InterlockedExchange(&s_jobchains[slot].kicked, 0);
        if (_InterlockedExchange(&s_jobchains[slot].from_entry, 0)) {
            jc_stop(slot, s_jobchains[slot].entry_ea, 0, 0, 0);
        } else if (s_jobchains[slot].halted) {
            const int same = vm_read64(s_jobchains[slot].pc) == s_jobchains[slot].halt_cmd;
            if (same && pass == 0 && !s_jobchains[slot].appended) {
                /* Run again with nothing new where the chain stopped: run it
                 * from its entry, as every Run used to. A title that runs the
                 * same fixed list over and over gets what it always got here;
                 * a title that appends has replaced that END first. If it has
                 * done so before, the last walk took the new list by itself and
                 * only the Run is late: from the entry, every old job would run
                 * again, on descriptors the title has reused since. */
                jc_stop(slot, s_jobchains[slot].entry_ea, 0, 0, 0);
            } else if (!same) {
                s_jobchains[slot].appended = 1;
                static int n_res = 0;
                if (PS3_LOG_FIRST(n_res, 4))
                    printf("[cellSpurs] chain 0x%08X: carries on at 0x%08X\n",
                           s_jobchains[slot].jc_ea, s_jobchains[slot].pc);
            }
        }
        jc_execute(slot);
        _InterlockedExchange(&s_jobchains[slot].running, 0);
        if (!s_jobchains[slot].kicked ||
            _InterlockedCompareExchange(&s_jobchains[slot].running, 1, 0) != 0)
            break;
    }
    /* Tell the application the chain is done, if its jobs could not. Without
     * this the walk finishes in silence and a thread waiting on the attached
     * queue never runs again. */
    if (s_jobchains[slot].stand_in) jc_signal_done(s_jobchains[slot].jc_ea, -1);
    return 0;
}

/* cellSpursRunJobChain -- start job chain execution (async, like the real one). */
/* cellSpursRunJobChain(const CellSpursJobChain* jobChain) -- ONE argument.
 *
 * This was declared (spurs, jobChain), so the ABI adapter fed it r3=spurs,
 * r4=<whatever>, and the chain it looked up was r4 -- never the handle
 * CreateJobChainWithAttribute registered. Every run logged
 * "UNKNOWN chain (no Create seen)" and returned CELL_OK without walking
 * anything, so the title sat in event_queue_receive waiting for SPU work that
 * was never started. Tokyo Jungle blocks its whole boot there.
 *
 * Verified against the guest: Create takes the chain in r4 (r3 is the CellSpurs)
 * and passes 0x02932A80; Run then arrives with r3=0x02932A80. Join and Shutdown
 * are the same one-argument shape. */
static s32 jc_start(u64 jc_ea, const char* who)
{
    static int s_off = -1;
    if (s_off < 0) s_off = getenv("PS3_NO_JOBCHAIN") ? 1 : 0;

    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea != (u32)jc_ea) continue;
        s_jobchains[i].run_count++;
        if (s_jobchains[i].run_count <= 3) {
            printf("[cellSpurs] %s(jc=0x%08X) run#%d entry=0x%08X\n",
                   who, (u32)jc_ea, s_jobchains[i].run_count, s_jobchains[i].entry_ea);
            jc_dump_commands(who, s_jobchains[i].entry_ea, 16);
        }
        if (s_off || !s_jobchains[i].entry_ea) return CELL_OK;
        /* A chain is never walked twice at once: a Run that finds it busy is
         * taken up by the walk in progress (jc_thread), not dropped. */
        _InterlockedExchange(&s_jobchains[i].kicked, 1);
        if (_InterlockedCompareExchange(&s_jobchains[i].running, 1, 0) == 0) {
            HANDLE th = CreateThread(NULL, 1u << 20, jc_thread, (LPVOID)(intptr_t)i, 0, NULL);
            if (th) CloseHandle(th);
            else s_jobchains[i].running = 0;
        }
        return CELL_OK;
    }
    printf("[cellSpurs] %s(jc=0x%08X) -- UNKNOWN chain (no Create seen)\n", who, (u32)jc_ea);
    return CELL_OK;
}

s32 cellSpursRunJobChain(u64 jc_ea)
{
    return jc_start(jc_ea, "RunJobChain");
}

/* cellSpursShutdownJobChain(CellSpursJobChain*) -- the other half of the pair.
 *
 * A title that starts a chain with Run/Kick ends it with Shutdown, then blocks
 * in Join until the chain has actually stopped. Leaving Shutdown unimplemented
 * is not harmless: the import logs UNIMPLEMENTED and returns whatever was in
 * r3, so the caller reads a garbage result for "did the shutdown take?" and a
 * title that checks it can decide the subsystem failed and tear itself down.
 *
 * Clearing `running` is what makes the pair honest: the host walker stops
 * grabbing new work, and the Join that follows has something true to observe.
 * Found in Tokyo Jungle, whose sound engine shuts its chain down during init
 * and then reports "failed to recv data from SPU" when the handshake does not
 * complete. */
s32 cellSpursShutdownJobChain(u64 jc_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] ShutdownJobChain(jc=0x%08X)\n", (u32)jc_ea);
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea == (u32)jc_ea) {
            /* No more passes for Runs that have not been taken up, and a later
             * Run starts at the entry, as it did before chains kept their pc. */
            _InterlockedExchange(&s_jobchains[i].kicked, 0);
            _InterlockedExchange(&s_jobchains[i].from_entry, 1);
            s_jobchains[i].running = 0;   /* stop the walker; Join can now succeed */
            return CELL_OK;
        }
    }
    /* Not one of ours: still CELL_OK -- the chain is, trivially, not running. */
    return CELL_OK;
}

/* cellSpursJoinJobChain(const CellSpursJobChain*) -- one argument, as above. */
s32 cellSpursJoinJobChain(u64 jc_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] JoinJobChain(jc=0x%08X)\n", (u32)jc_ea);
    /* Run/Kick walk the chain on a host thread, so Join has to wait for it.
     * Returning at once told the title its jobs were done while they were
     * still running. The Simpsons Arcade Game runs and joins a chain every
     * frame, and those jobs DMA the fragment programs and vertices of draws
     * already queued in the FIFO: the RSX drain then reached the draws first
     * (black frames, glyph quads built from half-written vertices), and the
     * next frame's Run was coalesced away while this walker was still busy,
     * so that frame's data was never written at all. */
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea != (u32)jc_ea) continue;
        while (s_jobchains[i].running) {
#ifdef _WIN32
            Sleep(0);
#else
            usleep(0);
#endif
        }
        /* Joined: the chain is finished, and a later Run starts it at its
         * entry again, as every Run did before chains kept their pc. */
        _InterlockedExchange(&s_jobchains[i].from_entry, 1);
    }
    return CELL_OK;
}

s32 cellSpursJobChainGetError(u64 jc_ea, u64 cause_out_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] JobChainGetError(jc=0x%08X)\n", (u32)jc_ea);
    if (cause_out_ea) vm_write32((u32)cause_out_ea, 0);
    return CELL_OK;
}

s32 cellSpursGetJobChainId(u64 jc_ea, u64 id_out_ea)
{
    if (!jc_ea || !id_out_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea == (u32)jc_ea) {
            vm_write32((u32)id_out_ea, (u32)i);
            return CELL_OK;
        }
    }
    vm_write32((u32)id_out_ea, 0);
    return CELL_OK;
}

/* cellSpursKickJobChain(CellSpursJobChain* jobChain, u8 numReadyCount)
 *
 * Two arguments, jobChain in r3 -- the same one-handle shape as Run/Join, not
 * (spurs, jobChain). It is the *other* way a title starts a chain: Run for one
 * that was created ready to go, Kick to hand the SPUs another `numReadyCount`
 * units of an already-created chain. Titles built on the WWS job manager use
 * Kick, so leaving this a no-op meant their chains were created and then never
 * walked -- which looks exactly like a hang with no error anywhere. */
s32 cellSpursKickJobChain(u64 jc_ea, u32 numReadyCount)
{
    (void)numReadyCount;
    return jc_start(jc_ea, "KickJobChain");
}

/* =========================================================================
 * SPURS queues (PPU<->SPU bounded FIFO; LBP's audio instance uses these).
 * Log-only bring-up: capture the shapes before wiring real state.
 * =====================================================================*/

/* SDK ABI (cell/spurs/queue.h):
 *   _cellSpursQueueInitialize(CellSpurs*, CellSpursTaskset*, CellSpursQueue*,
 *       const void* buffer, u32 size, u32 depth, CellSpursQueueDirection) */
s32 _cellSpursQueueInitialize(u64 spurs_ea, u64 taskset_ea, u64 queue_ea,
                              u64 buffer_ea, u32 size, u32 depth, u32 direction)
{
    (void)spurs_ea;
    if (!queue_ea || !buffer_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!size || !depth)         return CELL_SPURS_TASK_ERROR_INVAL;

    /* Same 128-byte big-endian line as the LF variant below, and the title's
     * own call says so: it passes q=0x032B2980 with buffer=0x032B2A00, exactly
     * 0x80 apart, just as its LFQueue passes 0x4059FD00/0x4059FD80. The
     * consumer is task 5 (image 1), whose CellSpursTaskArgument points into
     * this same 0x032B2xxx block and which reads the line with GETLLAR/PUTLLC,
     * so leaving it uninitialised handed recompiled SPU code a zero-depth
     * queue to reason about. */
    uint32_t q = (uint32_t)queue_ea;
    for (uint32_t o = 0; o < 128; o += 4) vm_write32(q + o, 0);
    /* Official PS3 SDK CellSpursQueue 128-byte BE layout (verified from
     * SPU cellSpursQueueTryPushBegin / PushEnd):
     *   +0x00 s32 pop       +0x04 s32 push
     *   +0x08 u32 size      +0x0C u32 depth
     *   +0x10 u64 buffer    +0x18 u32 eventPort (0xFFFFFFFF = none)
     *   +0x1C u32 direction (+0x70 u64 eaTaskset) */
    vm_write32(q + 0x08, size);
    vm_write32(q + 0x0C, depth);
    vm_write64(q + 0x10, (u64)(uint32_t)buffer_ea);
    vm_write32(q + 0x18, 0xFFFFFFFFu);
    vm_write32(q + 0x1C, direction);
    vm_write64(q + 0x70, (u64)(uint32_t)taskset_ea);
    memset(vm_base + (uint32_t)buffer_ea, 0, (size_t)size * depth);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] _QueueInitialize(taskset=0x%08X q=0x%08X buf=0x%08X size=%u depth=%u dir=%u) -> BE line written\n",
               (u32)taskset_ea, (u32)queue_ea, (u32)buffer_ea, size, depth, direction);
    return CELL_OK;
}

s32 cellSpursQueueClear(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] QueueClear(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}

/* SDK ABI: cellSpursQueueSize(CellSpursQueue*, unsigned int* size): the number of entries in the queue.
 *
 * Without a handler the import was unresolved: it returned CELL_OK without writing *size, so a title that waits for a
 * queue to drain (QueueSize, then a short sleep while the size is above zero) read stale stack and waited out its whole
 * retry budget every frame. The occupancy is the ring's: W0 (+0x00) the pop index, W1 (+0x04) the push index, both
 * normalised (~v marks an operation in progress) and running modulo 2*W3 (+0x0C, the depth), the same model
 * cellSpursQueuePushBody uses. A queue with no depth was never initialised. */
s32 cellSpursQueueSize(u64 queue_ea, u64 size_ea)
{
    if (!queue_ea || !size_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (queue_ea & 0x7F)       return CELL_SPURS_TASK_ERROR_ALIGN;

    uint32_t q   = (uint32_t)queue_ea;
    int32_t  w0  = (int32_t)vm_read32(q + 0x00);
    int32_t  w1  = (int32_t)vm_read32(q + 0x04);
    int32_t  mod = (int32_t)vm_read32(q + 0x0C);
    if (mod <= 0) return CELL_SPURS_TASK_ERROR_INVAL;

    int32_t  pop  = (w0 < 0) ? ~w0 : w0;
    int32_t  push = (w1 < 0) ? ~w1 : w1;
    uint32_t n    = (uint32_t)((pop > push) ? push - pop + 2 * mod : push - pop);
    vm_write32((uint32_t)size_ea, n);

    static int _n = 0;
    if (_n < 8 || (n && _n < 64))
        printf("[cellSpurs] QueueSize(q=0x%08X) -> %u (pop=%d push=%d mod=%d)\n", q, n, pop, push, mod);
    _n++;
    return CELL_OK;
}

/* SDK ABI: cellSpursQueuePushBody(CellSpursQueue*, const void* buffer, bool isBlocking) */
s32 cellSpursQueuePushBody(u64 queue_ea, u64 data_ea, u32 isBlocking)
{
    /* SPURS_QUEUE_PUSH=1 -- EXPERIMENT, off by default.
     *
     * A deliberately self-revealing probe rather than a finished push. The
     * waiter half of the protocol is known (see PROGRESS.md phase 19): the
     * 16-byte group at queue+0x20 is a ring of blocked task ids, byte[0] the
     * count and byte[13] the cursor. The DATA half is not: which ring slot an
     * element belongs in has never been observed, because nothing has ever
     * pushed and so the consumer has never taken its non-empty path.
     *
     * So push into a CANDIDATE slot (a counter kept in the push1 half of the
     * line at +0x0C), wake the registered waiter, and let the consumer's own
     * DMA say where it actually looks. Its read address names the correct slot
     * whether or not the guess was right, which turns one run into the answer.
     * Everything is logged for that reason. */
    static int s_exp = -1;
    if (s_exp < 0) s_exp = getenv("SPURS_QUEUE_PUSH") ? 1 : 0;

    static int _n = 0;
    if (!s_exp) {
        if (_n < 8)
            printf("[cellSpurs] QueuePushBody(q=0x%08X data=0x%08X blocking=%u)\n",
                   (u32)queue_ea, (u32)data_ea, isBlocking);
        else if (_n == 8)
            printf("[cellSpurs] QueuePushBody further logs suppressed\n");
        _n++;
        return CELL_OK;
    }

    if (!queue_ea || !data_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    uint32_t q   = (uint32_t)queue_ea;
    uint32_t sz  = vm_read32(q + 0x08);
    uint32_t dep = vm_read32(q + 0x0C);
    uint32_t buf = (uint32_t)vm_read64(q + 0x10);
    uint32_t tsp = (uint32_t)vm_read64(q + 0x70);      /* eaSignal: taskset */
    if (!sz || !dep || !buf) return CELL_SPURS_TASK_ERROR_INVAL;

    /* Derived ring model (see PROGRESS.md phase 22). Working the dataflow of
     * the consumer's decision at 0x12914..0x129D0 backwards:
     *
     *   r11 = normalise(W0)        W0 = queue+0x00
     *   r2  = normalise(W1)        W1 = queue+0x04
     *   r60 = W3                   W3 = queue+0x0C
     *     where normalise(v) is  cgti/nor/selb  ==  (v >= 0 ? v : ~v)
     *
     *   r81 = r2 - r11
     *   r79 = (r2 + r60) - (r11 - r60)  =  r2 - r11 + 2*r60
     *   r68 = (r11 > r2) ? r79 : r81    =  (r2 - r11) mod 2*r60
     *   ceqi r77, r68, 0                -> the EMPTY test
     *
     * and, separately at 0x129A8..0x129B8,
     *
     *   r14 = (r60 > r11) ? r11 : r11 - r60   =  index mod r60
     *
     * which is the buffer slot. So this is an ordinary ring: W0 is the pop
     * index, W1 the push index, indices run modulo 2*W3, and the slot is the
     * index modulo W3 -- the standard scheme that keeps "full" distinguishable
     * from "empty". W3 is therefore the depth.
     *
     * And that is the bug: the initialiser left queue+0x0C at ZERO, so r60 = 0
     * and the whole computation degenerates -- occupancy is (W1-W0) mod 0 and
     * the slot is index mod 0. With both indices at 0 the empty test is
     * trivially true, which is precisely why the consumer parked every time and
     * never once read the element buffer, whatever the producer wrote. */
    uint8_t* qp = vm_base + q;

    int32_t  sync  = (int32_t)vm_read32(q + 0x00);          /* W0, pop  */
    int32_t  tail  = (int32_t)vm_read32(q + 0x04);          /* W1, push */
    int32_t  mod   = (int32_t)vm_read32(q + 0x0C);          /* W3       */
    if (mod <= 0) mod = (int32_t)dep;                       /* pre-fix queues */

    int32_t  nsync = (sync < 0) ? ~sync : sync;             /* normalise */
    int32_t  cur   = (tail < 0) ? ~tail : tail;
    uint32_t slot  = (uint32_t)(cur % mod);

    memcpy(vm_base + buf + (size_t)slot * sz, vm_base + (uint32_t)data_ea, sz);

    int32_t  nxt   = (cur + 1) % (2 * mod);
    int32_t  ntail = nxt;
    vm_write32(q + 0x04, (uint32_t)ntail);

    /* Waiter ring at +0x20: byte[0] = count, byte[1..12] = task ids. */
    uint32_t waiters = qp[0x20];
    int woke = -1;
    if (waiters > 0 && waiters <= 3 && tsp) {
        /* The entry area is m_bs[1..3] ONLY -- bytes 0x21..0x23. Shifting the
         * whole 16-byte group (as a first cut of this did) walks straight over
         * direction at +0x24 and init at +0x2C and corrupts the header; the
         * trace caught it as direction turning from 00000002 into 00020000. */
        woke = qp[0x21];
        qp[0x21] = qp[0x22];
        qp[0x22] = qp[0x23];
        qp[0x23] = 0;
        qp[0x20] = (uint8_t)(waiters - 1);
        extern void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);
        spu_taskset_signal_task(tsp, (uint32_t)woke);
    }

    if (PS3_LOG_FIRST(_n, 16))
        printf("[cellSpurs] QueuePush#%d q=0x%08X slot=%u (cur=%u->%u) buf=0x%08X+0x%X "
               "size=%u depth=%u waiters=%u woke=%d sync=%d/%d tail=%d->%d taskset=0x%08X\n",
               _n, q, slot, cur, nxt, buf, slot * sz, sz, dep, waiters, woke, sync, nsync, tail, ntail, tsp);
    return CELL_OK;
}

/* SDK ABI: cellSpursQueuePopBody(CellSpursQueue* queue, void* buffer,
 *                                unsigned int isPeek, unsigned int isBlocking)
 * NID 0x91066667. Counterpart to SPU cellSpursQueueTryPushBegin / PushEnd. */
s32 cellSpursQueuePopBody(u64 queue_ea, u64 data_ea, u32 isPeek, u32 isBlocking)
{
    if (!queue_ea || !data_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (queue_ea & 0x7Fu)      return CELL_SPURS_TASK_ERROR_ALIGN;

    const uint32_t q   = (uint32_t)queue_ea;
    const uint32_t sz  = vm_read32(q + 0x08);
    const int32_t  mod = (int32_t)vm_read32(q + 0x0C);
    const uint32_t buf = (uint32_t)vm_read64(q + 0x10);
    if (!sz || mod <= 0 || !buf) return CELL_SPURS_TASK_ERROR_INVAL;

    int32_t pop = 0;
    for (;;) {
        const int32_t w0   = (int32_t)vm_read32(q + 0x00);
        const int32_t w1   = (int32_t)vm_read32(q + 0x04);
        const int32_t npop = (w0 < 0) ? ~w0 : w0;
        const int32_t npsh = (w1 < 0) ? ~w1 : w1;
        const int32_t occ  = (npop > npsh) ? (npsh - npop + 2 * mod) : (npsh - npop);
        if (w0 >= 0 && occ > 0) {
            pop = npop;
            break;
        }
        if (!isBlocking) return CELL_SPURS_TASK_ERROR_BUSY;
#ifdef _WIN32
        Sleep(1);
#else
        usleep(200);
#endif
    }

    const uint32_t slot = (uint32_t)(pop % mod);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    memcpy(vm_base + (uint32_t)data_ea, vm_base + buf + (size_t)slot * sz, sz);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const int32_t nxt = isPeek ? pop : ((pop + 1) % (2 * mod));
    if (!isPeek) vm_write32(q + 0x00, (uint32_t)nxt);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 16))
        printf("[cellSpurs] QueuePop#%d q=0x%08X slot=%u (%d->%d) size=%u depth=%d peek=%u blk=%u\n",
               _n, q, slot, pop, nxt, sz, mod, isPeek, isBlocking);
    return CELL_OK;
}

/* =========================================================================
 * Misc SPURS surface the title links (logged CELL_OK stubs).
 * =====================================================================*/

/* cellSpursRequestIdleSpu(spurs, wid, count): the workload may also run on up to
 * `count` SPUs beyond its ready count. Stored in the instance byte the
 * kernel reads (SPURS_WKL_IDLE2).
 *
 * An instance with 32 workloads has no idle counts: those bytes are the ready
 * counts of workloads 16-31, so storing one there started the wrong workload.
 * Starhawk's job manager names the answer it expects instead: it asserts unless
 * the call returns CELL_OK or 0x8041080F. */
s32 cellSpursRequestIdleSpu(u64 spurs_ea, u64 wid64, u64 count64)
{
    const u32 wid = (u32)wid64, count = (u32)count64;
    if (!spurs_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)spurs_ea, &si);
    if (rc) return rc;
    if (si->is2) { spurs_api_unlock(si); return CELL_SPURS_POLICY_MODULE_ERROR_STAT; }
    if (wid >= CELL_SPURS_MAX_WORKLOAD) { spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_INVAL; }
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;   /* same as SetMaxContention */
    }
    vm_write8(si->ea + SPURS_WKL_IDLE2 + wid, (u8)count);
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] RequestIdleSpu(spurs=0x%08X wid=%u count=%u)\n", (u32)spurs_ea, wid, count);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursGetInfo(u64 spurs_ea, u64 info_ea)
{
    struct SpursInst* si = spurs_inst_find((u32)spurs_ea);
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 4)) printf("[cellSpurs] GetInfo(spurs=0x%08X info=0x%08X)\n", (u32)spurs_ea, (u32)info_ea);
    if (info_ea) {
        vm_write32((u32)info_ea, si ? si->nspus : 1);   /* nSpus */
        for (int o = 4; o < 0x48; o += 4) vm_write32((u32)info_ea + o, 0);
        /* spuThreadGroup (0x24) and spuThreads[8] (0x28): ids the game passes to sys_spu_thread_write_snr to wake the
         * policy module of its own workload. They are pseudo ids that cellSpurs_post_snr resolves. */
        if (si) {
            u32 idx = (u32)(si - s_inst);
            vm_write32((u32)info_ea + 0x24, SPURS_SPU_TID(idx, 0xF));
            for (u32 n = 0; n < si->nspus && n < 8; n++)
                vm_write32((u32)info_ea + 0x28 + 4 * n, SPURS_SPU_TID(idx, n));
        }
    }
    return CELL_OK;
}

/* sys_spu_thread_write_snr on a pseudo SPU thread id of cellSpursGetInfo (see SPURS_SPU_TID). */
int cellSpurs_post_snr(u32 tid, u32 num, u32 val)
{
    if ((tid & 0xFF000000u) != SPURS_SPU_TID_BASE) return -1;
    u32 idx = (tid >> 4) & 0xF, n = tid & 0xF;
    if (idx >= MAX_SPURS_INST) return -1;
    u32 ea = __atomic_load_n(&s_inst[idx].ea, __ATOMIC_ACQUIRE);
    if (!ea || n >= s_inst[idx].nspus) return -1;
    return spurs_policy_post_snr(ea, n, num, val);
}

s32 cellSpursSetExceptionEventHandler(u64 spurs_ea, u64 handler_ea, u64 arg_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 4))
        printf("[cellSpurs] SetExceptionEventHandler(spurs=0x%08X handler=0x%08X)\n",
               (u32)spurs_ea, (u32)handler_ea);
    return CELL_OK;
}

s32 cellSpursGetWorkloadInfo(u64 spurs_ea, u32 wid, u64 info_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] GetWorkloadInfo(wid=%u info=0x%08X)\n", wid, (u32)info_ea);

    if (!spurs_ea || !info_ea)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID || !s_workloads[wid].in_use)
        return CELL_SPURS_CORE_ERROR_INVAL;

    /* CellSpursWorkloadInfo is a GUEST out-buffer (cell/spurs/workload_types.h),
     * big-endian, 32-bit pointers. This used to return CELL_OK writing NOTHING,
     * so the guest read whatever stale bytes sat at info_ea as the descriptor.
     * Fill the header from our workload mirror + the live BE instance counters;
     * zero the pointer/name/hook fields we do not track. Byte fields are single
     * bytes (endian-neutral); multi-byte fields go through vm_write* (BE). */
    const SpursWorkload* w = &s_workloads[wid];
    u32 base = (u32)info_ea;
    for (u32 o = 0; o < 0x30; o += 4) vm_write32(base + o, 0);   /* header clean */

    vm_write64(base + 0x00, w->data);                            /* data        */
    for (int b = 0; b < 8 && b < CELL_SPURS_MAX_SPU; b++)
        *(vm_base + base + 0x08 + b) = w->priority[b];           /* priority[8] */
    vm_write32(base + 0x10, (u32)(uintptr_t)w->pm);              /* policyModule (32-bit EA) */
    vm_write32(base + 0x14, w->sizePm);                          /* sizePolicyModule */
    /* nameClass/nameInstance (0x18/0x1C): not tracked -> left 0 by the zero above. */

    u32 se = (u32)spurs_ea;
    const struct SpursInst* si = spurs_inst_find(se);
    const int is2 = si && si->is2;
    *(vm_base + base + 0x20) = wkl_count_get(se, SPURS_WKL_CURCONT, wid, is2); /* contention */
    *(vm_base + base + 0x21) = (u8)w->minContention;                       /* minContention */
    *(vm_base + base + 0x22) = (u8)w->maxContention;                       /* maxContention */
    *(vm_base + base + 0x23) = *(vm_base + se + wkl_ready_off(wid));       /* readyCount   */
    /* idleSpuRequest; a CellSpurs2 uses those bytes for readyCount2. */
    *(vm_base + base + 0x24) = is2 ? 0 : *(vm_base + se + SPURS_WKL_IDLE2 + wid);
    *(vm_base + base + 0x25) = (vm_read16(se + wkl_signal_off(wid)) & wkl_signal_bit(wid)) ? 1 : 0;
    return CELL_OK;
}

static u32 spurs_shutdown_timeout_ms(void)
{
    static u32 v;
    if (!v) {
        const char* e = getenv("SPURS_SHUTDOWN_MS");
        long n = e ? atol(e) : 0;
        v = (n > 0) ? (u32)n : 2000u;
    }
    return v;
}

/* Shutdown stops new dispatch: the coordinator only starts a workload that is
 * enabled and in the runnable state. A policy already running carries on, and
 * WaitForWorkloadShutdown drains it, bounded by SPURS_SHUTDOWN_MS (default
 * 2000), so a title's teardown cannot free memory a policy is still using. */
s32 cellSpursShutdownWorkload(u64 spurs_ea, u32 wid)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] ShutdownWorkload(wid=%u)\n", wid);
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;

    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)spurs_ea, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }
    spu_lockline_lock();
    vm_base[si->ea + wkl_ready_off(wid)] = 0;
    ef_w16(si->ea + wkl_signal_off(wid),
           (u16)(vm_read16(si->ea + wkl_signal_off(wid)) & ~wkl_signal_bit(wid)));
    ef_line_end(si->ea);
    si->idle[wid] = 0;
    vm_write8(si->ea + wkl_state_off(wid), 3);
    vm_write32(si->ea + SPURS_WKL_ENABLED,
               vm_read32(si->ea + SPURS_WKL_ENABLED) & ~(0x80000000u >> wid));
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursWaitForWorkloadShutdown(u64 spurs_ea, u32 wid)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] WaitForWorkloadShutdown(wid=%u)\n", wid);
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;

    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)spurs_ea, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }
    /* Drop the registry lock while waiting: a policy on its way out takes
     * si->lock and then the registry lock, so holding it would stop the drain. */
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    const u32 timeout_ms = spurs_shutdown_timeout_ms();
    const DWORD t0 = GetTickCount();
    while (si->active[wid]) {
        const DWORD elapsed = GetTickCount() - t0;
        if (elapsed >= timeout_ms) { rc = CELL_SPURS_POLICY_MODULE_ERROR_BUSY; break; }
        SleepConditionVariableSRW(&si->wake, &si->lock, timeout_ms - elapsed, 0);
    }
    ReleaseSRWLockExclusive(&si->lock);
    return rc;
}

/* =========================================================================
 * Task LS patterns and context save area sizing.
 *
 * Saints Row 2 builds every taskset through this sequence (func_009F56E0):
 *
 *   _cellSpursTasksetAttributeInitialize(attr, ...)
 *   cellSpursTasksetAttributeSetName(attr, name)
 *   cellSpursTasksetAttributeSetTasksetSize(attr, size)
 *   cellSpursCreateTasksetWithAttribute(spurs, taskset, attr)
 *   ...
 *   _cellSpursQueueInitialize(...) / cellSpursQueueAttachLv2EventQueue(q)
 *   cellSpursTaskGetReadOnlyAreaPattern(&ro,   elf)
 *   cellSpursTaskGetContextSaveAreaSize (&size, &ls)   ls = default & ~ro
 *   _cellSpursTaskAttributeInitialize(attr2, .., size, &ls, ..)
 *
 * The ABI of the last two is not guesswork -- it is readable straight off the
 * call site. At 0x009F5878 the caller sets r3 = sp+0x70 and r4 = r25, where
 * r25 = sp+0x90 (set at 0x009F5744) is exactly the 16-byte pattern the two
 * `andc`+`std` pairs at 0x009F5888..0x009F5894 had just built. After the call
 * it does `lwz r11, 0x70(r1)` -- reading a u32 back out of r3 -- checks it
 * against 0x2D400 and bails if it does not fit, then stores the size and the
 * pattern pointer side by side at sp+0x84/sp+0x88 for the task attribute. So:
 *
 *   s32 cellSpursTaskGetContextSaveAreaSize(u32* size_out,
 *                                           const CellSpursTaskLsPattern* ls);
 *
 * A task's context save area holds the SPU register file plus every 2 KB local
 * store block the task may dirty; the read-only blocks (its code/rodata, which
 * can simply be reloaded from the ELF) are masked out by the caller first.
 * Local store is 256 KB and the pattern is 128 bits, so one bit == 2 KB.
 * =====================================================================*/

#define SPURS_LS_BLOCK      2048u    /* 256 KB local store / 128 pattern bits */
#define SPURS_CTX_HDR       2048u    /* 128 SPU registers x 16 bytes          */
#define SPURS_CTX_ALIGN     128u     /* CELL_SPURS_TASK_CONTEXT_SAVE_AREA_ALIGN */

/* cellSpursTaskGetReadOnlyAreaPattern(CellSpursTaskLsPattern* pattern,
 *                                     const void* elf)
 *
 * Mark the local-store blocks covered by the image's NON-writable PT_LOAD
 * segments. The caller clears these out of its default pattern, so anything we
 * fail to report simply ends up saved as well -- costing context space, never
 * correctness. Bit numbering is PPC-style (bit 0 = MSB of the first word), and
 * the size path below only ever popcounts the result, so a bit-order mistake
 * here cannot change the computed size.
 */
s32 cellSpursTaskGetReadOnlyAreaPattern(u64 pattern_ea, u64 elf_ea)
{
    if (!pattern_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    u64 word[2] = { 0, 0 };

    if (elf_ea) {
        const uint8_t* img = vm_base + (uint32_t)elf_ea;
        if (img[0] == 0x7F && img[1] == 'E' && img[2] == 'L' && img[3] == 'F' &&
            img[4] == 1 /*ELFCLASS32*/ && img[5] == 2 /*ELFDATA2MSB*/) {
            uint32_t e_phoff = ((uint32_t)img[0x1C] << 24) | ((uint32_t)img[0x1D] << 16) |
                               ((uint32_t)img[0x1E] << 8)  |  (uint32_t)img[0x1F];
            uint16_t e_phentsize = (uint16_t)((img[0x2A] << 8) | img[0x2B]);
            uint16_t e_phnum     = (uint16_t)((img[0x2C] << 8) | img[0x2D]);
            if (e_phentsize < 0x20) e_phentsize = 0x20;

            for (uint16_t i = 0; i < e_phnum; i++) {
                const uint8_t* ph = img + e_phoff + (size_t)i * e_phentsize;
                #define BE32(p) (((uint32_t)(p)[0] << 24) | ((uint32_t)(p)[1] << 16) | \
                                 ((uint32_t)(p)[2] << 8)  |  (uint32_t)(p)[3])
                uint32_t p_type  = BE32(ph + 0x00);
                uint32_t p_vaddr = BE32(ph + 0x08);
                uint32_t p_memsz = BE32(ph + 0x14);
                uint32_t p_flags = BE32(ph + 0x18);
                #undef BE32
                if (p_type != 1 /*PT_LOAD*/ || !p_memsz) continue;
                if (p_flags & 2 /*PF_W*/)                continue;   /* writable: must be saved */
                if ((uint64_t)p_vaddr + p_memsz > SPU_LS_SIZE) continue;

                uint32_t first = p_vaddr / SPURS_LS_BLOCK;
                uint32_t last  = (p_vaddr + p_memsz - 1) / SPURS_LS_BLOCK;
                for (uint32_t b = first; b <= last && b < 128; b++)
                    word[b >> 6] |= (u64)1 << (63 - (b & 63));
            }
        }
    }

    vm_write64((uint32_t)pattern_ea,     word[0]);
    vm_write64((uint32_t)pattern_ea + 8, word[1]);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] TaskGetReadOnlyAreaPattern(elf=0x%08X) -> %016llX %016llX\n",
               (u32)elf_ea, (unsigned long long)word[0], (unsigned long long)word[1]);
    return CELL_OK;
}

/* cellSpursTaskGetContextSaveAreaSize(u32* size_out,
 *                                     const CellSpursTaskLsPattern* lsPattern) */
s32 cellSpursTaskGetContextSaveAreaSize(u64 size_out_ea, u64 pattern_ea)
{
    if (!size_out_ea || !pattern_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    u64 hi = vm_read64((uint32_t)pattern_ea);
    u64 lo = vm_read64((uint32_t)pattern_ea + 8);

    uint32_t blocks = 0;
    for (int i = 0; i < 64; i++) {
        if (hi & ((u64)1 << i)) blocks++;
        if (lo & ((u64)1 << i)) blocks++;
    }

    uint32_t size = SPURS_CTX_HDR + blocks * SPURS_LS_BLOCK;
    size = (size + (SPURS_CTX_ALIGN - 1)) & ~(SPURS_CTX_ALIGN - 1);

    vm_write32((uint32_t)size_out_ea, size);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] TaskGetContextSaveAreaSize(ls=%016llX %016llX, %u blocks) -> %u (0x%X)\n",
               (unsigned long long)hi, (unsigned long long)lo, blocks, size, size);
    return CELL_OK;
}

/* cellSpursBarrierInitialize(CellSpursTaskset* taskset, CellSpursBarrier* barrier,
 *                            u32 total)
 *
 * A barrier is 128 bytes, 128-aligned, opaque in the SDK: the PPU only
 * initialises it, and the tasks of `taskset` meet at it from the SPU through
 * the barrier code linked into their own images. That code reads the count
 * of tasks still to arrive as a u32 at +0x04 and the owning taskset's EA at
 * +0x34, the layout reverse engineering of the SPU side has found; the rest
 * starts zeroed. Up to 128 tasks, one per taskset slot.
 */
s32 cellSpursBarrierInitialize(u64 taskset_ea, u64 barrier_ea, u32 total)
{
    if (!taskset_ea || !barrier_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if ((taskset_ea & 127u) || (barrier_ea & 127u)) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (!total || total > 128u) return CELL_SPURS_TASK_ERROR_INVAL;

    for (uint32_t o = 0; o < 128u; o += 8u) vm_write64((uint32_t)barrier_ea + o, 0);
    vm_write32((uint32_t)barrier_ea + 0x04, total);
    vm_write32((uint32_t)barrier_ea + 0x34, (uint32_t)taskset_ea);

    printf("[cellSpurs] BarrierInitialize(taskset=0x%08X, barrier=0x%08X, total=%u)\n",
           (u32)taskset_ea, (u32)barrier_ea, total);
    return CELL_OK;
}

/* cellSpursGetTasksetInfo(const CellSpursTaskset* taskset, CellSpursTasksetInfo* info)
 *
 * CellSpursTasksetInfo is 128 per-task entries of 0x48 bytes, then the
 * taskset's own fields: argument (u64, +0x2400), workload id (+0x2408), last
 * scheduled task (+0x240C), name, exception handler and its argument
 * (+0x2410..+0x241B), and the taskset's size (+0x241C). The taskset-level
 * fields are filled from the taskset itself; the per-task entries are left
 * zeroed, which reads as "no task", since nothing here tracks a task's state
 * the way the SPU kernel does. Twisted Metal's post-FX init reads the
 * workload id back from it.
 */
#define TSI_ARGUMENT     0x2400u
#define TSI_WORKLOAD     0x2408u
#define TSI_LAST_TASK    0x240Cu
#define TSI_SIZE         0x241Cu
#define TSI_BYTES        0x2420u

s32 cellSpursGetTasksetInfo(u64 taskset_ea, u64 info_ea)
{
    if (!taskset_ea || !info_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (taskset_ea & 127u) return CELL_SPURS_TASK_ERROR_ALIGN;

    const uint32_t ts = (uint32_t)taskset_ea, info = (uint32_t)info_ea;
    for (uint32_t o = 0; o < TSI_BYTES; o += 4u) vm_write32(info + o, 0);
    vm_write64(info + TSI_ARGUMENT, vm_read64(ts + CSTS_ARGS));
    vm_write32(info + TSI_WORKLOAD, vm_read32(ts + CSTS_WID));
    vm_write32(info + TSI_LAST_TASK, 0);
    vm_write32(info + TSI_SIZE, vm_read32(ts + CSTS_SIZE_FIELD));
    return CELL_OK;
}

/* NID 0x8F122EF8: the SDK supports the base and extended taskset sizes.
 * Attributes retain the existing host layout; creation writes guest BE fields. */
s32 cellSpursTasksetAttributeSetTasksetSize(CellSpursTasksetAttribute* attr, u32 size)
{
    u32 ea = (u32)(uintptr_t)attr;
    if (!ea) return (s32)0x80410911u;
    if (ea & 7u) return (s32)0x80410910u;
    if (size != 0x1900u && size != 0x2900u) return (s32)0x80410902u;
    if (!spurs_guest_range_valid(ea, sizeof(*attr))) return (s32)0x8041090Du;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    attr->tasksetSize = size;
    return CELL_OK;
}

/* cellSpursQueueAttachLv2EventQueue(CellSpursQueue*)
 * The queue's completion signalling runs through our own event-flag path, so
 * there is no lv2 queue to bind; accept and log. */
s32 cellSpursQueueAttachLv2EventQueue(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] QueueAttachLv2EventQueue(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}

/* ---- LFQueue ---------------------------------------------------------------
 *
 * The other end of this queue is a title's own SPU task, which edits the
 * queue's 128-byte line with GETLLAR/PUTLLC, so the line itself is the
 * interface. This layout is read from both halves of the pop in Starhawk's
 * decompression task (SPU image at EA 0xD67F00: LS 0x9CD8 takes a slot, LS
 * 0xA168 gives it back). Big-endian:
 *
 *   0x00 u16 pops done      0x02 u16 pops done beyond a gap (top bit = next)
 *   0x06 u16 next slot to pop
 *   0x08 u16 pushes done    0x0A u16 pushes done beyond a gap
 *   0x0E u16 next slot to push
 *   0x10 u32 entry size     0x14 u32 depth     0x18 u64 buffer, + 1 if ANY2ANY
 *   0x20 event ports        0x24 u32 direction 0x2C u32 set up
 *   0x30 u16 counters of the tasks asleep on an empty queue
 *   0x32 u16[15] their ids, (workload id << 8) | task id
 *   0x50 the same for pushers asleep on a full queue
 *   0x70 u64 owner: a taskset, or the SPURS instance + 1
 *
 * Slots count modulo twice the depth. The counters are 5 bits each, modulo 30:
 * read << 10 | resumed << 5 | written. An ANY2ANY queue keeps them at 0x04 and
 * 0x0C. (cellSpursQueue is a different line, with its depth at 0x0C; the host
 * struct in libs/sync/cellSync.c is a third thing.) */
enum {
    LFQ_POP_DONE = 0x00, LFQ_ANY_SLEEPERS = 0x04, LFQ_PUSH_DONE = 0x08, LFQ_PUSH_GAPS = 0x0A,
    LFQ_PUSH_NEXT = 0x0E, LFQ_SIZE = 0x10, LFQ_DEPTH = 0x14, LFQ_BUFFER = 0x18, LFQ_PORTS = 0x20,
    LFQ_DIRECTION = 0x24, LFQ_V1 = 0x28, LFQ_INIT = 0x2C, LFQ_SLEEPERS = 0x30, LFQ_SLEEPER_IDS = 0x32,
    LFQ_PUSH_SLEEPERS = 0x50, LFQ_OWNER = 0x70,
    LFQ_PPU2SPU = 2, LFQ_ANY2ANY = 3, LFQ_INIT_DONE = 2
};

s32 _cellSpursLFQueueInitialize(u64 owner_ea, u64 queue_ea, u64 buffer_ea,
                                u32 size, u32 depth, u32 direction)
{
    if (!queue_ea || !buffer_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!size || size > 0x4000u || (size & 15u) || !depth || depth > 0x7FFFu || direction > LFQ_ANY2ANY)
        return CELL_SPURS_TASK_ERROR_INVAL;
    if ((queue_ea & 127u) || (buffer_ea & 15u)) return CELL_SPURS_TASK_ERROR_ALIGN;

    const uint32_t q = (uint32_t)queue_ea;
    const int any = direction == LFQ_ANY2ANY;
    for (uint32_t o = 0; o < 128; o += 4) vm_write32(q + o, 0);
    vm_write32(q + LFQ_SIZE, size);
    vm_write32(q + LFQ_DEPTH, depth);
    vm_write64(q + LFQ_BUFFER, (u64)((uint32_t)buffer_ea | (any ? 1u : 0u)));
    vm_write32(q + LFQ_PORTS, any ? 0xFFFF0000u : 0xFFFFFFFFu);   /* none attached */
    vm_write32(q + LFQ_DIRECTION, direction);
    vm_write64(q + LFQ_OWNER, (u64)(uint32_t)owner_ea);
    if (any) {
        vm_write32(q + LFQ_V1, 0xFFFFFFFFu);
        vm_write16(q + LFQ_SLEEPERS, 0xFFFFu);
        vm_write16(q + LFQ_PUSH_SLEEPERS, 0xFFFFu);
    }
    vm_write32(q + LFQ_INIT, LFQ_INIT_DONE);

    memset(vm_base + (uint32_t)buffer_ea, 0, (size_t)size * depth);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] _LFQueueInitialize(owner=0x%08X q=0x%08X buf=0x%08X size=%u depth=%u dir=%u)\n",
               (u32)owner_ea, (u32)queue_ea, (u32)buffer_ea, size, depth, direction);
    return CELL_OK;
}

s32 cellSpursLFQueueAttachLv2EventQueue(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] LFQueueAttachLv2EventQueue(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}

/* _cellSpursLFQueuePushBody(queue, entry, isBlocking) */
s32 _cellSpursLFQueuePushBody(u32 queue_ea, u32 entry_ea, u32 isBlocking)
{
    if (!queue_ea || !entry_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if ((queue_ea & 127u) || (entry_ea & 15u)) return CELL_SPURS_TASK_ERROR_ALIGN;
    const u32 q = queue_ea, direction = vm_read32(q + LFQ_DIRECTION);
    if (vm_read32(q + LFQ_INIT) != LFQ_INIT_DONE) return CELL_SPURS_TASK_ERROR_STAT;
    if (direction != LFQ_PPU2SPU && direction != LFQ_ANY2ANY) return CELL_SPURS_TASK_ERROR_PERM;
    const u32 size = vm_read32(q + LFQ_SIZE), depth = vm_read32(q + LFQ_DEPTH), span = depth * 2u;
    const u32 buffer = vm_read32(q + LFQ_BUFFER + 4) & ~1u, owner = vm_read32(q + LFQ_OWNER + 4);
    const u32 counters = q + (direction == LFQ_ANY2ANY ? LFQ_ANY_SLEEPERS : LFQ_SLEEPERS);

    /* Until there is a free slot, and no more unfinished pushes than the 16
     * bits at LFQ_PUSH_GAPS can track.
     * ponytail: a full queue is polled. The console sleeps on the event queue
     * cellSpursLFQueueAttachLv2EventQueue makes; do that if a title spends time here. */
    u32 next, unfinished;
    for (;;) {
        spu_lockline_lock();
        next = ef_r16(q + LFQ_PUSH_NEXT);
        unfinished = (next + span - ef_r16(q + LFQ_PUSH_DONE)) % span;
        if ((next + span - ef_r16(q + LFQ_POP_DONE)) % span < depth && unfinished < 16u) break;
        spu_lockline_unlock();
        if (!isBlocking) return CELL_SPURS_TASK_ERROR_AGAIN;
#ifdef _WIN32
        Sleep(1);
#else
        usleep(200);
#endif
    }

    /* Take the slot, fill it and finish it in one step under the line lock, so
     * no SPU can see it half done. An SPU task pushing to an ANY2ANY queue may
     * still hold an earlier slot: then ours waits beyond the gap. */
    memcpy(vm_base + buffer + (next % depth) * size, vm_base + entry_ea, size);
    ef_w16(q + LFQ_PUSH_NEXT, (u16)((next + 1u) % span));
    u32 done = ef_r16(q + LFQ_PUSH_DONE), gaps = ef_r16(q + LFQ_PUSH_GAPS) | (0x8000u >> unfinished);
    u32 ring = ef_r16(counters), read = (ring >> 10) & 31u, wake = 0;
    u16 ids[16];
    for (; gaps & 0x8000u; gaps = (gaps << 1) & 0xFFFFu) {
        done = (done + 1u) % span;
        if (read != (ring & 31u)) {   /* one sleeper for each finished push */
            ids[wake++] = ef_r16(q + LFQ_SLEEPER_IDS + 2u * (read % 15u));
            read = (read + 1u) % 30u;
        }
    }
    ef_w16(q + LFQ_PUSH_DONE, (u16)done);
    ef_w16(q + LFQ_PUSH_GAPS, (u16)gaps);
    ef_w16(counters, (u16)((ring & 0x83FFu) | (read << 10)));
    ef_line_end(q);   /* before signalling: signal_task takes its own locks */

    for (u32 i = 0; i < wake; i++)
        spu_taskset_signal_task(owner & 15u ? spurs_sleeper_taskset(owner & ~15u, ids[i] >> 8) : owner,
                                ids[i] & 0xFFu);
    return CELL_OK;
}
