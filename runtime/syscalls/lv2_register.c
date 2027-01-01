/*
 * ps3recomp - LV2 syscall registration
 *
 * Calls all sys_X_init functions to populate the syscall dispatch table
 * with real HLE handlers.
 *
 * Registration order matters for conflicting syscall numbers:
 * timers are registered before events, so event handlers take precedence
 * for the colliding numbers (141, 142, 145). Timer sleep/time functions
 * remain available as direct C calls for the runtime to use.
 */

#include <stdlib.h>   /* calloc, free */
#include "ps3emu/nid.h"   /* ps3_compute_nid (static inline) */
#include "lv2_syscall_table.h"
#include "lv2_lock_line.h"
#include "sys_ppu_thread.h"
#include "sys_mutex.h"
#include "sys_cond.h"
#include "sys_semaphore.h"
#include "sys_rwlock.h"
#include "sys_event.h"
#include "sys_timer.h"
#include "sys_memory.h"
#include "sys_vm.h"
#include "sys_fs.h"
extern void sys_rsx_init(lv2_syscall_table* tbl);   /* libs/video/sys_rsx.c */
extern void sys_raw_spu_init(lv2_syscall_table* tbl);   /* runtime/spu/spu_raw.c */
extern void spu_raw_note_image(uint32_t src_ea, uint32_t entry);

/* Guest scratch for an SPU ELF staged by sys_spu_image_open, which reads the
 * file in and then re-enters the import path with it. Shares the 16 MB region
 * below the TLS block (0x0E000000) with the segment tables built by
 * sys_spu_image_import: those grow up from 0x0D000000, these from the halfway
 * mark, so the two only meet after ~350k segment records. */
#define SPU_IMAGE_STAGE_BASE 0x0D800000u
#define SPU_IMAGE_STAGE_END  0x0E000000u
#define SPU_IMAGE_STAGE_MAX  0x00100000u   /* 1 MB: an SPU image is <=256 KB + headers */
#include "ps3emu/spu_fallback.h"
#include "../spu/spu_lifted_job.h"   /* spu_run_interp_job — run un-lifted SPU images */
#include "../spu/spu_lifted_thread.h" /* run a thread's own image, lifted */
#include "../spu/spu_context.h"       /* the architectural context that runs it */
#include "../spu/spu_workload.h"   /* the content-fingerprint registry */
#include "sys_event.h"

#include <stdio.h>
#include <string.h>

#include "../platform/win32_compat.h"   /* QueryPerformanceCounter shim for the SPU_SPEED timing */
#include "ps3emu/log_first.h"
#include "ps3emu/thread_name.h"

/* ---------------------------------------------------------------------------
 * TTY syscalls (used by PS3 CRT for debug output)
 *
 * sys_tty_read  (402) — read from TTY (stdin)
 * sys_tty_write (403) — write to TTY (stdout/stderr)
 *
 * These are among the most commonly called syscalls in CRT startup.
 * -----------------------------------------------------------------------*/

extern uint8_t* vm_base;

static int64_t sys_tty_write(ppu_context* ctx)
{
    /* s32 sys_tty_write(s32 ch, const void* buf, u32 len, u32* pwritelen) */
    uint32_t ch     = (uint32_t)ctx->gpr[3];
    uint32_t buf_ea = (uint32_t)ctx->gpr[4];
    uint32_t len    = (uint32_t)ctx->gpr[5];
    uint32_t pwr_ea = (uint32_t)ctx->gpr[6];

    (void)ch; /* channel number, ignored */

    if (buf_ea && len > 0 && vm_base) {
        /* Write guest string data to host stderr */
        fwrite(vm_base + buf_ea, 1, len, stderr);
        fflush(stderr);
        /* TTY_BT=<substring>: dump the guest LR back-chain whenever the title
         * prints a line containing it. The two hooks below do exactly this for
         * one hardcoded string each, which only ever helped the title they were
         * written for. A title's own error message is the cheapest breakpoint
         * there is -- it fires exactly when the thing went wrong, in the thread
         * it went wrong on -- so make it a knob rather than an edit.
         *
         * Virtua Fighter 5: TTY_BT="Command Buffer Overflow" names the AMGL
         * function whose free-space check is failing. */
        { static const char* pat = (const char*)1;
          if (pat == (const char*)1) pat = getenv("TTY_BT");
          if (pat && *pat && len < 4096) {
              char tmp[512]; uint32_t n = len < 511 ? len : 511;
              memcpy(tmp, vm_base + buf_ea, n); tmp[n] = 0;
              if (strstr(tmp, pat)) {
                  static int _n = 0;
                  if (PS3_LOG_FIRST(_n, 4)) {
                      uint32_t sp = (uint32_t)ctx->gpr[1];
                      fprintf(stderr, "[TTY_BT] \"%.70s\" tid=%llu cia=0x%08X lr=0x%08X chain:",
                              tmp, (unsigned long long)ctx->thread_id,
                              (uint32_t)ctx->cia, (uint32_t)ctx->lr);
                      for (int i = 0; i < 24 && sp && sp < 0x10000000u; i++) {
                          uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                          nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                          if (nsp <= sp || nsp >= 0x10000000u) break;
                          uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                          lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                          fprintf(stderr, " %08X", lr); sp = nsp;
                      }
                      fprintf(stderr, "\n"); fflush(stderr);
                  }
              }
          } }

        /* CRI error back-chain (YDKJ_CRIBT=1): dump the guest LR chain when a CRI
         * null-pointer / criFs error is printed, to locate the failing call. */
        if (getenv("YDKJ_CRIBT") && len < 4096) {
            char tmp[256]; uint32_t n = len < 255 ? len : 255;
            memcpy(tmp, vm_base + buf_ea, n); tmp[n] = 0;
            if (strstr(tmp, "NULL pointer") || strstr(tmp, "E2004090") || strstr(tmp, "CRICRS")) {
                static int _cb = 0; if (PS3_LOG_FIRST(_cb, 4)) {
                    uint32_t sp = (uint32_t)ctx->gpr[1];
                    fprintf(stderr, "[CRIBT] \"%.60s\" cia=0x%08X lr=0x%08X chain:", tmp,
                            (uint32_t)ctx->cia, (uint32_t)ctx->lr);
                    for (int i = 0; i < 24 && sp && sp < 0x10000000u; i++) {
                        uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                        nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                        if (nsp <= sp || nsp >= 0x10000000u) break;
                        uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                        lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                        fprintf(stderr, " %08X", lr); sp = nsp;
                    }
                    fprintf(stderr, "\n"); fflush(stderr);
                }
            }
        }
        /* YDKJ_ASSERTBT: the libspurs _cellSpursIsLaunchedFromTuner assertion (which
         * aborts the SPURS task subsystem) prints through here. Dump the guest LR +
         * back-chain to locate the asserting function so it can be suppressed. */
        if (getenv("YDKJ_ASSERTBT") && len < 4096) {
            char tmp[256]; uint32_t n = len < 255 ? len : 255;
            memcpy(tmp, vm_base + buf_ea, n); tmp[n] = 0;
            if (strstr(tmp, "ASSERT") || strstr(tmp, "Tuner") || strstr(tmp, "usertrace") ||
                strstr(tmp, "libspurs")) {
                static int _ab = 0; if (PS3_LOG_FIRST(_ab, 4)) {
                    uint32_t sp = (uint32_t)ctx->gpr[1];
                    fprintf(stderr, "\n[ASSERTBT] \"%.70s\" cia=0x%08X lr=0x%08X chain:", tmp,
                            (uint32_t)ctx->cia, (uint32_t)ctx->lr);
                    for (int i = 0; i < 28 && sp && sp < 0x10000000u; i++) {
                        uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                        nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                        if (nsp <= sp || nsp >= 0x10000000u) break;
                        uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                        lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                        fprintf(stderr, " %08X", lr); sp = nsp;
                    }
                    fprintf(stderr, "\n"); fflush(stderr);
                }
            }
        }
        /* POOL CORRUPTION TRACE: when the game's debug allocator reports a bad
         * block / wrong pool / zeroed sentinel, dump the host call chain (resolved
         * to guest funcs) to find who passed/corrupted the block. */
        if (len < 4096) {
            char ptmp[256]; uint32_t pn = len < 255 ? len : 255;
            memcpy(ptmp, vm_base + buf_ea, pn); ptmp[pn] = 0;
            if (strstr(ptmp, "Pool possibly") || strstr(ptmp, "Bad signature") ||
                strstr(ptmp, "double-deallocate") ||
                strstr(ptmp, "out of memory on request")) {
                extern void ppu_log_host_chain(const char*);
                static int _pn = 0;
                if (PS3_LOG_FIRST(_pn, 3)) { fprintf(stderr, "[POOLTRACE] %.90s\n", ptmp); ppu_log_host_chain("pool-corrupt"); }
            }
        }
        /* DIAGNOSTIC (FLOW_PSSGTRACE=1): when the title logs a PhyreEngine
         * init failure, dump the guest back-chain so we can locate the failing
         * function (the message itself goes through here, not _sys_printf). */
        if (getenv("FLOW_PSSGTRACE") && len < 4096) {
            char tmp[256]; uint32_t n = len < 255 ? len : 255;
            memcpy(tmp, vm_base + buf_ea, n); tmp[n] = 0;
            /* The PhyreEngine failure message is written in fragments, so no
             * single buffer holds "PSSG". Dump the back-chain for any fragment
             * carrying init/error/Phyre keywords. */
            if (strstr(tmp, "PSSG") || strstr(tmp, "Init") || strstr(tmp, "App") ||
                strstr(tmp, "fail") || strstr(tmp, "Error") || strstr(tmp, "rror") ||
                strstr(tmp, "PSpu") || strstr(tmp, "ation") || strstr(tmp, "Mystery")) {
                uint32_t sp = (uint32_t)ctx->gpr[1];
                fprintf(stderr, "[pssg-bt] tty_write \"%.50s\" lr=0x%08X\n", tmp, (uint32_t)ctx->lr);
                /* The back-chain below is unreliable under the DRAIN/fragment
                 * model (LR slots read 0); the host-backtrace mapper is not. */
                { extern void ppu_guest_callstack(const char*); ppu_guest_callstack("tty"); }
                for (int i = 0; i < 28 && sp && sp < 0x10000000u; i++) {
                    uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                    nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                    if (nsp <= sp || nsp >= 0x10000000u) break;
                    uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                    lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                    fprintf(stderr, "[pssg-bt]   #%d lr=0x%08X\n", i, lr);
                    sp = nsp;
                }
                fflush(stderr);
            }
        }
    }

    /* Write back the number of bytes written */
    if (pwr_ea && vm_base) {
        uint32_t be_len = ((len >> 24) & 0xFF) | ((len >> 8) & 0xFF00) |
                          ((len << 8) & 0xFF0000) | ((len << 24) & 0xFF000000);
        memcpy(vm_base + pwr_ea, &be_len, 4);
    }

    return 0; /* CELL_OK */
}

static int64_t sys_tty_read(ppu_context* ctx)
{
    /* s32 sys_tty_read(s32 ch, void* buf, u32 len, u32* preadlen) */
    uint32_t prd_ea = (uint32_t)ctx->gpr[6];

    /* No TTY input available — return 0 bytes read */
    if (prd_ea && vm_base)
        memset(vm_base + prd_ea, 0, 4);

    return 0;
}

/* ---------------------------------------------------------------------------
 * Registration
 * -----------------------------------------------------------------------*/

#define SYS_TTY_READ   402
#define SYS_TTY_WRITE  403

/* ---------------------------------------------------------------------------
 * Stateful SPU thread group tracker
 *
 * We don't execute SPU programs — SPURS job queues, SPU tasks, and raw SPU
 * threads all resolve to an empty "thread completed normally" result. But
 * the PPU-side wrappers (PhyreEngine's SPURS wrapper in particular) check
 * returned IDs, out-param cause/status fields, and per-thread exit codes
 * after every call. A flat "return 0" stub leaves the out-params as heap
 * garbage and the wrapper then throws a C++ exception.
 *
 * This tracker assigns monotonically-increasing IDs, walks a small state
 * machine, and writes all the out-params each syscall is documented to
 * set. It doesn't try to emulate actual SPU work — the group transitions
 * straight from STARTED to STOPPED with exit code 0.
 *
 * Cause values match the public Sony SDK headers:
 *   GROUP_EXIT       = 0x0001 — sys_spu_thread_group_exit() was called
 *   ALL_THREADS_EXIT = 0x0002 — all threads completed their entry fn
 *   TERMINATED       = 0x0004 — sys_spu_thread_group_terminate() fired
 * -----------------------------------------------------------------------*/

#define SPU_GROUP_STATE_INITIALIZED  0
#define SPU_GROUP_STATE_READY        1
#define SPU_GROUP_STATE_RUNNING      2
#define SPU_GROUP_STATE_STOPPED      3
#define SPU_GROUP_STATE_DESTROYED    4

#define SPU_GROUP_CAUSE_GROUP_EXIT        0x0001u
#define SPU_GROUP_CAUSE_ALL_THREADS_EXIT  0x0002u
#define SPU_GROUP_CAUSE_TERMINATED        0x0004u

#define MAX_SPU_GROUPS   32
#define MAX_SPU_THREADS  (MAX_SPU_GROUPS * 8)

#ifdef _WIN32
#  include <windows.h>
typedef HANDLE spu_thread_handle_t;
typedef HANDLE spu_thread_event_t;
#else
#  include <pthread.h>
#  include <errno.h>
typedef pthread_t spu_thread_handle_t;
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             done;
} spu_thread_event_t;
#endif

typedef struct {
    int      in_use;
    uint32_t tid;            /* thread id (unique across all groups) */
    uint32_t group_id;       /* parent group */
    uint32_t index;          /* slot within the group */
    int32_t  exit_status;
    uint32_t entry_point;    /* initial SPU image entry (informational) */
    /* Args block passed via sys_spu_thread_initialize (.args_ea) and
     * sys_spu_thread_set_argument (per-thread). For SPURS this holds the
     * 4 register-style args (arg1..arg4) packed into a guest struct.
     * The PPU fallback receives args_ea so it can decode whatever format
     * the registered job expects. */
    uint32_t args_ea;
    uint32_t args_size;
    /* The four u64 arguments, COPIED when the thread is initialized rather than
     * read at start time. lv2 copies them there, and games reuse one guest args
     * block for every thread in a group, rewriting it between calls -- reading
     * it lazily hands every thread the last thread's values. */
    uint64_t args[4];
    uint32_t img_ea;         /* sys_spu_image descriptor EA (for LS segment load) */
    /* Real SPU execution: the architectural context a thread running its own
     * lifted image owns, allocated at group_start and holding that thread's
     * local store. NULL for fallback and interpreter threads. */
    struct spu_context* sctx;
    uint64_t spu_cfg;        /* sys_spu_thread_{set,get}_spu_cfg */
    /* Async fallback execution. host_thread is set when group_start spawned
     * a host thread for this SPU thread's PPU fallback; finish_event is
     * signalled when the handler returns; running indicates the thread is
     * still in flight. group_join waits on finish_event for each running
     * thread. */
    spu_thread_handle_t host_thread;
    spu_thread_event_t  finish_event;
    int                 running;
    int                 host_live;   /* host_thread spawned and not yet closed or joined */
    spu_ppu_fallback_fn fb_handler;
    void*               fb_user;
    /* Live spu_context while a lifted worker is running on its host thread
     * (a stack local there), so the PPU can poke its mailbox and wake it. */
    void*               live_ctx;
    /* Command written by sys_spu_thread_write_spu_mb and not yet consumed.
     * Handed to the next lifted run as its inbound mailbox word. */
    uint32_t            pending_inmbox;
    /* Virtual local store. Real SPU has 256 KB. Allocated lazily on first
     * sys_spu_thread_write_ls / read_ls. PPU fallbacks can also reach this
     * via the public spu_thread_get_local_store() helper, simulating the
     * common pattern where the PPU writes job state into LS, the SPU runs
     * and writes results back to LS, then PPU reads them. */
    uint8_t*            local_store;
    /* sys_spu_thread_connect_event(thread, eq, et): binds this SPU thread's
     * outbound interrupt-mailbox events to a PPU event queue. When the SPU
     * writes WrOutIntrMbox (or stop-and-signals), the runtime delivers an event
     * to connected_queue so PPU code blocked in sys_event_queue_receive wakes. */
    uint32_t            connected_queue;
    uint32_t            connect_spup;
    /* sys_spu_thread_connect_event(id, eq, et, spup) binds ONE queue per
     * SPU PORT, and a thread commonly has several. MultiStream binds spup
     * 0x2A to its command/completion queue and spup 0x01 to its printf
     * queue. Keeping a single connected_queue let the second bind clobber
     * the first, so every reply went to the printf server and the PPU
     * waiting on the command queue never woke. */
    struct { uint32_t spup; uint32_t queue; } evt_bind[8];
    int                 evt_bind_n;
} spu_thread_t;

typedef struct {
    int      in_use;
    uint32_t id;
    int      state;
    uint32_t num_threads;
    uint32_t thread_indices[8];  /* table index into s_spu_threads */
    char     name[32];
    int32_t  exit_status;        /* final ppu-side status the group reports */
    uint32_t cause;              /* how the group ended */
    /* Event queue connected via sys_spu_thread_group_connect_event[_all_threads].
     * When the group transitions to STOPPED (in group_join), an event is pushed
     * into this queue with source = SYS_SPU_THREAD_GROUP_EVENT (0x100..) so
     * PPU code blocked on sys_event_queue_receive wakes up. */
    uint32_t event_queue_id;
    uint32_t user_event_ports[64];
} spu_group_t;

static spu_group_t  s_spu_groups[MAX_SPU_GROUPS];
static spu_thread_t s_spu_threads[MAX_SPU_THREADS];
static uint32_t     s_spu_next_group_id  = 0x1000;
static uint32_t     s_spu_next_thread_id = 0x2000;
static int          s_spu_initialized    = 0;

static spu_group_t* spu_find_group(uint32_t id)
{
    for (int i = 0; i < MAX_SPU_GROUPS; i++) {
        if (s_spu_groups[i].in_use && s_spu_groups[i].id == id)
            return &s_spu_groups[i];
    }
    return NULL;
}

static spu_group_t* spu_alloc_group(void)
{
    for (int i = 0; i < MAX_SPU_GROUPS; i++) {
        if (!s_spu_groups[i].in_use) {
            memset(&s_spu_groups[i], 0, sizeof(s_spu_groups[i]));
            s_spu_groups[i].in_use = 1;
            s_spu_groups[i].id     = s_spu_next_group_id++;
            s_spu_groups[i].state  = SPU_GROUP_STATE_INITIALIZED;
            s_spu_groups[i].exit_status = 0;
            s_spu_groups[i].cause  = SPU_GROUP_CAUSE_ALL_THREADS_EXIT;
            /* A slot that has not been given a thread by sys_spu_thread_initialize
             * must not read as index 0: every per-group loop would then start,
             * join or free s_spu_threads[0], which belongs to another group. */
            for (int k = 0; k < 8; k++)
                s_spu_groups[i].thread_indices[k] = MAX_SPU_THREADS;
            return &s_spu_groups[i];
        }
    }
    return NULL;
}

static spu_thread_t* spu_find_thread(uint32_t tid)
{
    for (int i = 0; i < MAX_SPU_THREADS; i++) {
        if (s_spu_threads[i].in_use && s_spu_threads[i].tid == tid)
            return &s_spu_threads[i];
    }
    return NULL;
}

static spu_thread_t* spu_alloc_thread(void)
{
    for (int i = 0; i < MAX_SPU_THREADS; i++) {
        if (!s_spu_threads[i].in_use) {
            memset(&s_spu_threads[i], 0, sizeof(s_spu_threads[i]));
            s_spu_threads[i].in_use = 1;
            s_spu_threads[i].tid    = s_spu_next_thread_id++;
            return &s_spu_threads[i];
        }
    }
    return NULL;
}

static void vm_write_be32(uint32_t guest_addr, uint32_t val)
{
    extern uint8_t* vm_base;
    if (!vm_base || !guest_addr) return;
    uint8_t* p = vm_base + guest_addr;
    p[0] = (uint8_t)(val >> 24);
    p[1] = (uint8_t)(val >> 16);
    p[2] = (uint8_t)(val >>  8);
    p[3] = (uint8_t)(val);
}

static uint32_t vm_read_be32(uint32_t guest_addr)
{
    extern uint8_t* vm_base;
    if (!vm_base || !guest_addr) return 0;
    const uint8_t* p = vm_base + guest_addr;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] <<  8) | (uint32_t)p[3];
}

/* syscall 872: sys_ss_get_open_psid(CellSsOpenPSID* psid { u64 high; u64 low })
 * Returns the console "Open PSID" (a per-console PSN/NP identity, also used for
 * save-data/trophy keying). The prior unimplemented stub returned without
 * touching the out-param, so the caller (an LBP 1.30 boot job) read heap
 * garbage. Fill it — zeros, matching RPCS3's default unconfigured console_psid —
 * and return CELL_OK. */
/* Online, every player needs their own: titles use it to tell consoles apart.
 * Simpsons Arcade hashes it into the key each player announces when joining a
 * match, and with every console at zero the host took the joining player for
 * itself and never gave them a slot. PS3_OPEN_PSID=<32 hex digits> sets it;
 * otherwise the player's name derives one (np_psnr_identity: --username,
 * PS3_NP_ONLINE_ID, or the OS login when online); otherwise it stays zero, so
 * offline saves keyed on it are untouched. */
extern const char* np_psnr_identity(void);   /* libs/network/np_psnr.c */
static void open_psid(uint32_t w[4])
{
    const char* e = getenv("PS3_OPEN_PSID");
    const char* id = np_psnr_identity();
    w[0] = w[1] = w[2] = w[3] = 0;
    if (e && strlen(e) >= 32) {
        for (int i = 0; i < 4; i++) {
            char part[9];
            memcpy(part, e + i * 8, 8);
            part[8] = 0;
            w[i] = (uint32_t)strtoul(part, NULL, 16);
        }
    } else if (id && *id) {
        uint32_t h = 2166136261u;   /* FNV-1a, re-seeded per word */
        for (int i = 0; i < 4; i++) {
            for (const char* p = id; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
            w[i] = h;
            h ^= 0x9E3779B9u;
        }
    }
}

static int64_t sys_ss_get_open_psid_handler(ppu_context* ctx)
{
    uint32_t ptr = (uint32_t)ctx->gpr[3];
    if (ptr) {
        uint32_t w[4];
        open_psid(w);
        vm_write_be32(ptr + 0,  w[0]);   /* high[63:32] */
        vm_write_be32(ptr + 4,  w[1]);   /* high[31:0]  */
        vm_write_be32(ptr + 8,  w[2]);   /* low[63:32]  */
        vm_write_be32(ptr + 12, w[3]);   /* low[31:0]   */
    }
    ctx->gpr[3] = 0;   /* CELL_OK */
    return 0;
}

/* sys_spu_initialize(nspu, nrawspu) — one-shot global init */
static int64_t sys_spu_initialize_handler(ppu_context* ctx)
{
    uint32_t nspu    = (uint32_t)ctx->gpr[3];
    uint32_t nrawspu = (uint32_t)ctx->gpr[4];
    fprintf(stderr, "[SPU] initialize(nspu=%u, nrawspu=%u)\n", nspu, nrawspu);
    fflush(stderr);
    s_spu_initialized = 1;
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_group_create(out_id_ea, num, prio, attr_ea)
 *
 * lv2 signature per RPCS3's sys_spu.h (oracle, no code copied): r5 is the
 * group PRIORITY (an int), NOT a name pointer. The name lives inside the
 * attribute struct, sys_spu_thread_group_attribute (BE):
 *   +0 u32 nsize (name length incl. NUL), +4 u32 name ptr, +8 s32 type.
 * The previous version read r5 directly as name_ea, so it could never
 * read a real group name (it dereferenced the priority integer as a
 * pointer) and never captured the priority at all. */
static int64_t sys_spu_thread_group_create_handler(ppu_context* ctx)
{
    extern uint8_t* vm_base;
    uint32_t out_ea   = (uint32_t)ctx->gpr[3];
    uint32_t num      = (uint32_t)ctx->gpr[4];
    int32_t  prio     = (int32_t)ctx->gpr[5];
    uint32_t attr_ea  = (uint32_t)ctx->gpr[6];
    fprintf(stderr, "[SPU] thread_group_create(num=%u prio=%d)\n", num, prio);

    spu_group_t* g = spu_alloc_group();
    if (!g) {
        fprintf(stderr, "[SPU] group_create: out of groups\n");
        fflush(stderr);
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_EAGAIN;
        return (int64_t)ctx->gpr[3];
    }
    if (num > 8) num = 8;
    g->num_threads = num;

    int32_t  gtype   = 0;
    uint32_t name_ea = 0;
    if (attr_ea) {
        uint32_t nsize = vm_read_be32(attr_ea + 0);
        name_ea        = vm_read_be32(attr_ea + 4);
        gtype          = (int32_t)vm_read_be32(attr_ea + 8);
        if (!nsize) name_ea = 0;
    }
    if (name_ea && vm_base) {
        const char* src = (const char*)(vm_base + name_ea);
        size_t i = 0;
        for (; i < sizeof(g->name) - 1 && src[i]; i++)
            g->name[i] = src[i];
        g->name[i] = 0;
    }

    vm_write_be32(out_ea, g->id);

    fprintf(stderr, "[SPU] group_create -> id=0x%X num=%u prio=%d type=0x%X name=%.31s\n",
            g->id, num, prio, gtype, g->name);
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* HLE SPURS kernel (YDKJ_SPURSKERNEL): libsre hands its 5 cellSpurs SPU threads
 * an EMPTY image (the firmware SPU kernel can't run as static-recompiled code),
 * so group_start would instantly complete them and the SPURS handler asserts the
 * SPU side is dead. Instead, register THIS as the threads' PPU fallback: it runs
 * as a host "SPU" that keeps the group genuinely RUNNING. Minimal first version
 * idles; the full version polls the SPURS taskset (ctx = args_ea) and dispatches
 * the title's lifted SPU task images. */
#define YDKJ_SPURS_KERNEL_ENTRY 0x5B555253u  /* 'SURS' marker entry */
/* Project-side runner: runs the REAL lifted SPURS SPU kernel (sk_a, lifted in
 * the title build, not the runtime lib) on this SPU thread. Set by the project
 * at startup (src/ydkj_spurs_kernel.c). If unset, fall back to the idle loop. */
int32_t (*g_ydkj_spurs_kernel_run)(uint32_t tid, uint32_t args_ea) = 0;
static int32_t ydkj_hle_spurs_kernel(uint32_t tid, uint32_t args_ea,
                                     uint32_t args_size, void* user)
{
    (void)args_size; (void)user;
    fprintf(stderr, "[HLE-SPURS] kernel SPU tid=0x%X ctx=0x%08X running\n", tid, args_ea);
    fflush(stderr);
    if (g_ydkj_spurs_kernel_run)
        return g_ydkj_spurs_kernel_run(tid, args_ea);   /* run the lifted kernel */
    /* Keep the group running so the SPURS handler sees a live SPU. */
    for (int i = 0; i < 1200; i++) {
#ifdef _WIN32
        Sleep(50);
#else
        struct timespec ts = {0, 50*1000*1000}; nanosleep(&ts, 0);
#endif
    }
    return 0;
}

/* sys_spu_thread_initialize(out_tid_ea, group_id, thread_num, img_ea, attr_ea, args_ea) */
static int64_t sys_spu_thread_initialize_handler(ppu_context* ctx)
{
    uint32_t out_tid_ea = (uint32_t)ctx->gpr[3];
    uint32_t group_id   = (uint32_t)ctx->gpr[4];
    uint32_t thread_num = (uint32_t)ctx->gpr[5];
    uint32_t img_ea     = (uint32_t)ctx->gpr[6];
    /* attr_ea         = (uint32_t)ctx->gpr[7];  // unused */
    uint32_t args_ea    = (uint32_t)ctx->gpr[8];

    spu_group_t* g = spu_find_group(group_id);
    if (!g) {
        fprintf(stderr, "[SPU] thread_init: group 0x%X not found\n", group_id);
        fflush(stderr);
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_ESRCH;
        return (int64_t)ctx->gpr[3];
    }
    spu_thread_t* t = spu_alloc_thread();
    if (!t) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_EAGAIN;
        return (int64_t)ctx->gpr[3];
    }
    t->group_id = group_id;
    t->index    = thread_num;
    /* Record the SPURS kernel context EA (the SPU thread's argument) so the
     * event layer can dispatch the title's real lifted SPU task runtime against
     * it when a PPU thread blocks waiting for SPU completion. */
    { extern uint32_t g_ydkj_spurs_ctx_ea; if (args_ea) g_ydkj_spurs_ctx_ea = args_ea; }
    /* Optional title hook: run the real lifted SPURS kernel on this SPU thread's
     * context (libsre leaves the kernel image empty + never starts the group). */
    { extern void (*g_spurs_kernel_hook)(uint32_t); if (g_spurs_kernel_hook) g_spurs_kernel_hook(args_ea); }
    /* Read entry point from the SPU image struct if available.
     * sys_spu_image layout: type/entry/segs/nsegs — entry at +4. */
    if (img_ea) t->entry_point = vm_read_be32(img_ea + 4);
    t->img_ea    = img_ea;
    t->args_ea   = args_ea;
    t->args_size = 0;  /* not known until decoder reads it; sys_spu_thread_args is 32 B */
    /* lv2 copy semantics: take the four u64s now (see spu_thread_t.args). */
    for (int a = 0; a < 4; a++) {
        uint64_t hi = args_ea ? vm_read_be32(args_ea + (uint32_t)a * 8)     : 0;
        uint64_t lo = args_ea ? vm_read_be32(args_ea + (uint32_t)a * 8 + 4) : 0;
        t->args[a] = (hi << 32) | lo;
    }

    /* Empty image (entry=0) OR the real SPURS kernel-A entry (0x818, now that
     * _sys_spu_image_import parses the kernel ELF) on a cellSpurs SPU thread ->
     * route to the HLE SPURS kernel (YDKJ_SPURSKERNEL) so group_start runs a live
     * SPU instead of an instant no-op. */
    if ((t->entry_point == 0 || t->entry_point == 0x818) && getenv("YDKJ_SPURSKERNEL")) {
        t->entry_point = YDKJ_SPURS_KERNEL_ENTRY;
        static int s_reg = 0;
        if (!s_reg) { s_reg = 1;
            spu_register_ppu_fallback(YDKJ_SPURS_KERNEL_ENTRY, ydkj_hle_spurs_kernel, 0); }
    }

    if (getenv("SPU_IMG_DUMP") && img_ea && thread_num == 0) {
        uint32_t type  = vm_read_be32(img_ea + 0);
        uint32_t entry = vm_read_be32(img_ea + 4);
        uint32_t segs  = vm_read_be32(img_ea + 8);
        uint32_t nsegs = vm_read_be32(img_ea + 12);
        fprintf(stderr, "[SPUIMG] img=0x%08X type=0x%X entry=0x%X segs=0x%08X nsegs=%u\n",
                img_ea, type, entry, segs, nsegs);
        for (uint32_t s = 0; s < nsegs && s < 8; s++) {
            uint32_t b = segs + s * 0x18;  /* sys_spu_segment: type,ls,size,src(pa64) */
            fprintf(stderr, "[SPUIMG]  seg%u type=0x%X ls=0x%X size=0x%X src=0x%08X%08X\n",
                    s, vm_read_be32(b+0), vm_read_be32(b+4), vm_read_be32(b+8),
                    vm_read_be32(b+0x10), vm_read_be32(b+0x14));
        }
        fflush(stderr);
    }

    if (thread_num < 8)
        g->thread_indices[thread_num] = (uint32_t)(t - s_spu_threads);

    /* EXPERIMENT (YDKJ_SPUREADY): the lifted libsre cellSpursInitialize busy-polls the
     * SPU-thread descriptor field at img_ea+0x38 (e.g. 0x101671A8) for a non-zero
     * "thread created/ready" status BEFORE it populates the SPURS instance / starts the
     * group — but nothing in our HLE ever writes it (real lv2 does). Write the tid there
     * to clear the poll so libsre can proceed past init. Diagnostic; value may need tuning. */
    if (img_ea && getenv("YDKJ_SPUREADY")) {
        uint32_t before = vm_read_be32(img_ea + 0x38);
        vm_write_be32(img_ea + 0x38, t->tid);
        fprintf(stderr, "[SPUREADY] wrote tid=0x%X to img+0x38=0x%08X (was 0x%08X)\n",
                t->tid, img_ea + 0x38, before);
        fflush(stderr);
    }

    vm_write_be32(out_tid_ea, t->tid);

    fprintf(stderr, "[SPU] thread_init group=0x%X index=%u img=0x%08X args=0x%08X -> tid=0x%X entry=0x%08X\n",
            group_id, thread_num, img_ea, args_ea, t->tid, t->entry_point);
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* Reserved stack for an SPU host thread. Lifted SPU code turns a guest loop
 * into a chain of host calls, so a thread that gets the host default -- 512 KB
 * on Darwin against 16 MB on Windows -- dies inside code that has done nothing
 * wrong. SPU_HOST_STACK_BIG raises it further for chasing a runaway chain. */
static size_t spu_host_stack_bytes(void)
{
    return getenv("SPU_HOST_STACK_BIG") ? (size_t)512 * 1024 * 1024
                                   : (size_t)16 * 1024 * 1024;
}

#ifndef _WIN32
/* pthread_create with that stack, falling back to the host default if the size
 * is refused -- a thread with a small stack beats no thread at all. */
static int spu_spawn_host_thread(spu_thread_handle_t* out,
                                 void* (*fn)(void*), void* arg)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    int rc = EINVAL;
    if (pthread_attr_setstacksize(&attr, spu_host_stack_bytes()) == 0)
        rc = pthread_create(out, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        rc = pthread_create(out, NULL, fn, arg);
    return rc;
}
#endif

/* Done with the host thread of an SPU thread's last run: close its handle
 * (Windows) or join it (POSIX, or detach it when it may still be running).
 * group_join only did this for a thread still running when the guest joined,
 * but both thread procs clear `running` as they finish, so a thread that was
 * already done kept its handle, and on POSIX was never joined, which leaves
 * its stack mapped. Called at join, before a restart and at group destroy. */
static void spu_host_thread_reap(spu_thread_t* t, int wait)
{
    if (!t->host_live) return;
#ifdef _WIN32
    (void)wait;
    if (t->host_thread) CloseHandle(t->host_thread);
    t->host_thread = NULL;
#else
    if (wait) {
        pthread_join(t->host_thread, NULL);
        pthread_mutex_destroy(&t->finish_event.mu);
        pthread_cond_destroy(&t->finish_event.cv);
    } else {
        pthread_detach(t->host_thread);
    }
#endif
    t->host_live = 0;
}

/* Host-thread entry for a thread running its image's own lifted SPU code.
 *
 * Everything SPU here is in runtime/spu/spu_lifted_thread.c; this is the part
 * that belongs to the group state machine: apply the classified stop to the
 * thread and, for a GROUP_EXIT, to the group, then release group_join. */
#ifdef _WIN32
static DWORD WINAPI spu_exec_thread_proc(LPVOID arg)
#else
static void* spu_exec_thread_proc(void* arg)
#endif
{
#ifdef _WIN32
    { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); }  /* let SO reach the reporter */
#endif
    spu_thread_t* t = (spu_thread_t*)arg;
    { const spu_group_t* g = spu_find_group(t->group_id);
      ps3_thread_name("spu %s:%u", g && g->name[0] ? g->name : "group", t->index); }
    spu_lifted_thread_result r;
    spu_lifted_thread_run(t->sctx, &r);
    t->exit_status = r.exit_status;
    if (r.group_exit) {
        spu_group_t* g = spu_find_group(t->group_id);
        if (g) {
            g->exit_status = r.group_status;
            /* Say the group exited on its own request. group_join used to
             * overwrite the cause unconditionally, which made a guest-initiated
             * sys_spu_thread_group_exit indistinguishable from every thread
             * simply running out. */
            g->cause = SPU_GROUP_CAUSE_GROUP_EXIT;
        }
    }
#ifdef _WIN32
    t->running = 0;
    SetEvent(t->finish_event);
    return 0;
#else
    pthread_mutex_lock(&t->finish_event.mu);
    t->running = 0;
    t->finish_event.done = 1;
    pthread_cond_broadcast(&t->finish_event.cv);
    pthread_mutex_unlock(&t->finish_event.mu);
    return NULL;
#endif
}

/* Host-thread entry for a PPU-fallback SPU thread. */
#ifdef _WIN32
static DWORD WINAPI spu_fallback_thread_proc(LPVOID arg)
#else
static void* spu_fallback_thread_proc(void* arg)
#endif
{
#ifdef _WIN32
    { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); }  /* let SO reach the reporter */
#endif
    spu_thread_t* t = (spu_thread_t*)arg;
    { const spu_group_t* g = spu_find_group(t->group_id);
      ps3_thread_name("spu-hle %s:%u", g && g->name[0] ? g->name : "group", t->index); }
    int32_t rc = 0;
    if (t->fb_handler) {
        rc = t->fb_handler(t->tid, t->args_ea, t->args_size, t->fb_user);
    }
    t->exit_status = rc;
    /* EXPERIMENT (RD_SPU_DONE_EVENT): on SPU thread completion, deliver an event
     * to the connected queue -- PPU code may block in sys_event_queue_receive for
     * the SPU's completion signal (which normally comes from a WrOutIntrMbox the
     * SPU issues before finishing). Tests whether the render hang is that wait. */
    if (getenv("RD_SPU_DONE_EVENT") && t->connected_queue) {
        extern int sys_event_queue_push_by_id(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t);
        sys_event_queue_push_by_id(t->connected_queue,
            ((uint64_t)t->tid << 32) | 0x2u, (uint64_t)(uint32_t)rc, 0, 0);
        fprintf(stderr, "[SPU-DONE-EVT] tid=0x%X rc=0x%X -> queue=%u\n",
                t->tid, rc, t->connected_queue);
    }
    /* Mark complete and signal anyone waiting in group_join. */
#ifdef _WIN32
    t->running = 0;
    SetEvent(t->finish_event);
    return 0;
#else
    pthread_mutex_lock(&t->finish_event.mu);
    t->running = 0;
    t->finish_event.done = 1;
    pthread_cond_broadcast(&t->finish_event.cv);
    pthread_mutex_unlock(&t->finish_event.mu);
    return NULL;
#endif
}

/* Load a sys_spu_image's segments into a 256 KB local store. COPY segments
 * (type 1) are memcpy'd from their guest source EA; FILL segments (type 2) are
 * zeroed. Mirrors sys_spu_image_import's segment layout {type,ls_start,size,
 * src(pa64)} (0x18 bytes each). Returns the entry point, or 0 on failure. */
static uint32_t spu_load_image_to_ls(uint32_t img_ea, uint8_t* ls)
{
    if (!img_ea || !ls || !vm_base) return 0;
    uint32_t entry = vm_read_be32(img_ea + 4);
    uint32_t segs  = vm_read_be32(img_ea + 8);
    uint32_t nsegs = vm_read_be32(img_ea + 12);
    for (uint32_t s = 0; s < nsegs && s < 64; s++) {
        uint32_t b        = segs + s * 0x18;
        uint32_t type     = vm_read_be32(b + 0x00);
        uint32_t ls_start = vm_read_be32(b + 0x04) & (SPU_LS_SIZE - 1);
        uint32_t size     = vm_read_be32(b + 0x08);
        uint32_t src_lo   = vm_read_be32(b + 0x14);
        if (ls_start + size > SPU_LS_SIZE) size = SPU_LS_SIZE - ls_start;
        if (type == 1 && src_lo)              /* COPY: guest EA -> LS */
            memcpy(ls + ls_start, vm_base + src_lo, size);
        else if (type == 2)                   /* FILL: zero */
            memset(ls + ls_start, 0, size);
    }
    return entry;
}

/* PPU-fallback that runs an un-lifted SPU thread via the interpreter. Registered
 * for the currently-instant-completing thread groups when RD_SPU_INTERP is set
 * (see group_start). Loads the thread's image into its LS and interprets from
 * the entry point; DMA/mailbox/event ops go through the shared channel ABI. */
static uint8_t* spu_thread_get_or_alloc_ls(spu_thread_t* t);   /* fwd (defined below) */
/* Lifted raw-SPU-thread runner (spu_lifted_fallback.c); declared here so
 * group_start can recognise it and run such workers synchronously. */
extern int32_t spu_registry_fallback(uint32_t, uint32_t, uint32_t, void*);

static int32_t spu_interp_fallback(uint32_t tid, uint32_t args_ea,
                                   uint32_t args_size, void* user)
{
    (void)args_size; (void)user;
    spu_thread_t* t = spu_find_thread(tid);
    if (!t) return -1;
    uint8_t* ls = spu_thread_get_or_alloc_ls(t);
    if (!ls) return -1;
    uint32_t entry = spu_load_image_to_ls(t->img_ea, ls);
    if (getenv("SPU_ARGS_DUMP") && vm_base && args_ea) {
        fprintf(stderr, "[SPU-ARGS] tid=0x%X args@0x%08X:", tid, args_ea);
        for (int i = 0; i < 8; i++) fprintf(stderr, " %08X", vm_read_be32(args_ea + i*4));
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[SPU-INTERP] tid=0x%X entry=0x%05X img=0x%08X args=0x%08X -> interpreting\n",
            tid, entry, t->img_ea, args_ea);
    int32_t sc = spu_run_interp_job(ls, entry, args_ea, -1,  /* pure interp: no fast-path rejoin */
                                    t->tid, t->group_id, 0); /* identify for mbox->event delivery */
    { extern uint32_t g_spu_interp_last_pc; extern uint64_t g_spu_interp_steps;
      fprintf(stderr, "[SPU-INTERP] tid=0x%X done (stop=0x%X, %llu insns, last pc=0x%05X)\n",
              tid, sc, (unsigned long long)g_spu_interp_steps, g_spu_interp_last_pc); }
    return sc;
}

/* Per-frame sim-SPU dispatch. The game runs its SPU jobs as persistent workers:
 * after init they stop, then each frame the game event-port-sends a work-
 * descriptor EA and waits on the SPU's completion queue. Re-run the SPU whose
 * connected completion queue is `comp_queue`, feeding `work_ea` into its inbound
 * mailbox (its first rdch InMbox), so it DMAs that frame's descriptor, computes,
 * and signals completion -- satisfying the PPU's wait. Returns 1 if dispatched. */
int spu_dispatch_frame_by_queue(uint32_t comp_queue, uint32_t work_ea)
{
    if (!getenv("RD_SPU_INTERP")) return 0;
    /* Two callers reach here: an event-port send, which carries the frame's
     * work descriptor in data2, and the blocking-receive path, which has none
     * and passes 0. A worker started without a descriptor reads an empty inbox,
     * takes the 0 as its descriptor EA and DMAs its results to the zero page --
     * hundreds of thousands of 128-byte PUTs to EA 0 and no output anywhere.
     * Remember the last descriptor seen per queue and reuse it when the
     * receive path re-runs the same worker. */
    static uint32_t last_work[64];
    if (comp_queue < 64) {
        if (work_ea) last_work[comp_queue] = work_ea;
        else         work_ea = last_work[comp_queue];
    }
    for (uint32_t i = 0; i < MAX_SPU_THREADS; i++) {
        spu_thread_t* t = &s_spu_threads[i];
        if (!t->in_use || t->connected_queue != comp_queue || !t->img_ea) continue;
        uint8_t* ls = spu_thread_get_or_alloc_ls(t);
        if (!ls) return 0;
        uint32_t entry = spu_load_image_to_ls(t->img_ea, ls);
        fprintf(stderr, "[SPU-FRAME] tid=0x%X q=%u work=0x%08X -> re-run\n",
                t->tid, comp_queue, work_ea);
        /* Seed the inbound mailbox with the work descriptor when we HAVE one.
         * spu_run_interp_job treats 0 as "do not seed", so the blocking-receive
         * dispatch -- which is called with no descriptor -- behaves exactly as
         * before, while an event-port send delivers its real data2.
         *
         * This used to be gated behind RD_SPU_FRAME_MBOX and passed 0 either
         * way, because force-seeding had made a worker spin. That spin was the
         * seed being 0: the receive path calls us with work_ea = 0, the solver
         * took that as its descriptor EA and DMA'd results to address 0 -- half
         * a million PUTs into the zero page, no progress, and the fluid's vertex
         * buffer left untouched. Seeding only a real descriptor keeps the
         * completion handshake intact and gives the workers their input. */
        /* SPU_WORKDESC_DUMP=1: the work descriptor the PPU hands the worker. Its
         * pointers are where the job DMAs from and to, so a job that writes
         * only scratch is either reading the wrong descriptor or the descriptor
         * does not name the buffer we expect. */
        { static int _wd = -1; if (_wd < 0) _wd = getenv("SPU_WORKDESC_DUMP") ? 1 : 0;
          if (_wd && work_ea > 0x1000000u && vm_base) { static int _n = 0; if (PS3_LOG_FIRST(_n, 3)) {
              fprintf(stderr, "[WORKDESC] tid=0x%X ea=0x%08X:%c", t->tid, work_ea, 10);
              for (int r = 0; r < 16; r++) {
                  fprintf(stderr, "  +0x%03X:", r * 16);
                  for (int c = 0; c < 4; c++)
                      fprintf(stderr, " %08X", vm_read_be32(work_ea + r*16 + c*4));
                  fprintf(stderr, "%c", 10);
              } } } }
        { static int _wh = -1; if (_wh < 0) _wh = getenv("SPU_WORKDESC_HDR") ? 1 : 0;
          if (_wh && work_ea > 0x1000000u && vm_base) { static int _n = 0; if (PS3_LOG_FIRST(_n, 40))
              fprintf(stderr, "[WORKHDR] tid=0x%X ea=0x%08X w0=%u w1=%u f2=%g f3=%g%c",
                      t->tid, work_ea, vm_read_be32(work_ea), vm_read_be32(work_ea+4),
                      (double)*(const float*)&(const uint32_t){0}, 0.0, 10); }
          if (_wh && work_ea > 0x1000000u && vm_base) { } }
        { static int _sd = -1; if (_sd < 0) _sd = getenv("SPU_SEED_DBG") ? 1 : 0;
          if (_sd) { static int _n = 0; if (PS3_LOG_FIRST(_n, 12))
              fprintf(stderr, "[SPU-SEED] tid=0x%X entry=0x%05X args=0x%08X seed=0x%08X%c",
                      t->tid, entry, t->args_ea, work_ea, 10); } }
        /* Do NOT seed the inbound mailbox. It is the reply channel for the
         * SPU's own sys_spu_thread_receive_event (stop 0x110) service, and the
         * worker's spu_printf helper treats a non-empty inbox as EBUSY. The
         * work descriptor reaches the SPU through that service instead. */
        LARGE_INTEGER _t0, _t1, _fq; QueryPerformanceCounter(&_t0);
        int32_t frc = spu_run_interp_job(ls, entry, t->args_ea, -1, t->tid, t->group_id,
                                         getenv("RD_SPU_FRAME_MBOX") ? work_ea : 0u);
        { static int _sp = -1; if (_sp < 0) _sp = getenv("SPU_SPEED") ? 1 : 0;
          if (_sp) { QueryPerformanceCounter(&_t1); QueryPerformanceFrequency(&_fq);
              extern uint64_t g_spu_interp_steps;
              double sec = (double)(_t1.QuadPart - _t0.QuadPart) / (double)_fq.QuadPart;
              static int _n = 0; if (PS3_LOG_FIRST(_n, 20))
                  fprintf(stderr, "[spu-speed] tid=0x%X %llu insns in %.3f s = %.1f M/s%c",
                          t->tid, (unsigned long long)g_spu_interp_steps, sec,
                          sec > 0 ? g_spu_interp_steps / sec / 1e6 : 0.0, 10); } }
        { extern uint32_t g_spu_interp_last_pc; extern uint64_t g_spu_interp_steps;
          fprintf(stderr, "[SPU-FRAME] tid=0x%X done (stop=0x%X, %llu insns, last pc=0x%05X)\n",
                  t->tid, frc, (unsigned long long)g_spu_interp_steps, g_spu_interp_last_pc); }
        return 1;
    }
    return 0;
}

/* The thread's image as the guest holds it: its source address, its size (0 when there is none) and content
 * fingerprint, and whether lifted code is registered for those bytes (*iid is then its image id). */
static size_t spu_thread_image(const spu_thread_t* t, uint32_t* src, uint64_t* fp, int* iid, int* registered)
{
    extern uint32_t ps3_spu_image_source_ea(uint32_t img_ea);
    *src = ps3_spu_image_source_ea(t->img_ea);
    *fp = 0;
    *registered = 0;
    const size_t isz = *src ? spu_elf_image_size(vm_base + *src, 1u << 20) : 0;
    if (isz) {
        *fp = spu_workload_fingerprint(vm_base + *src, isz);
        *registered = spu_workload_find_img(*fp, iid) != 0;
    }
    return isz;
}

/* The registry id of the lifted image whose bytes this thread's sys_spu_image holds, or 0 when there is none. Two
 * images can have code at the same entry point (SPU programs all start near 0xD0..0xF0), and the entry alone
 * resolves to whichever registered first; the image's own bytes say which one the thread is. */
static int spu_thread_image_id(const spu_thread_t* t)
{
    uint32_t src; uint64_t fp; int iid = 0, registered;
    if (!t->img_ea || !vm_base) return 0;
    return spu_thread_image(t, &src, &fp, &iid, &registered) && registered ? iid : 0;
}

/* sys_spu_thread_group_start(id) */
static int64_t sys_spu_thread_group_start_handler(ppu_context* ctx)
{
    uint32_t id = (uint32_t)ctx->gpr[3];
    spu_group_t* g = spu_find_group(id);
    /* An unknown group is ESRCH (it was a bare -1). */
    if (!g) { ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_ESRCH; return (int64_t)ctx->gpr[3]; }
    /* Starting a group whose thread is still running is ESTAT. For a lifted
     * thread it would run spu_lifted_thread_setup over the live context and
     * spawn a second host thread on it. */
    for (uint32_t i = 0; i < g->num_threads && i < 8; i++) {
        uint32_t idx = g->thread_indices[i];
        if (idx < MAX_SPU_THREADS && s_spu_threads[idx].in_use &&
            *(volatile int*)&s_spu_threads[idx].running && s_spu_threads[idx].sctx) {
            fprintf(stderr, "[SPU] group_start id=0x%X: thread 0x%X still running -> CELL_ESTAT\n",
                    id, s_spu_threads[idx].tid);
            ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_ESTAT;
            return (int64_t)ctx->gpr[3];
        }
    }
    g->state = SPU_GROUP_STATE_RUNNING;
    /* This run has produced no cause yet. group_join now preserves a cause a
     * thread reported, so a group id started a second time has to begin with a
     * clean one or it would report the previous run's exit forever. */
    g->cause       = 0;
    g->exit_status = 0;

    /* DIAG (YDKJ_INSTDUMP): dump the CellSpurs instance at group_start time, to
     * see whether libsre has populated it BEFORE the SPU kernel threads spawn.
     *
     * The address is one title's, and the read used to happen on every group
     * start of every title. A runtime whose guest memory is the full 4 GB
     * reservation gets away with that; one that maps only what it has handed
     * out faults here, in a diagnostic, before the title has done anything
     * wrong. So the read is off unless asked for, and it is bounds-checked
     * against what the runtime knows of the mapped range: ppu_vm_size is 0
     * where the whole 32-bit space is backed and there is nothing to check,
     * and otherwise the size of the arena. */
    { extern uint8_t* vm_base; extern uint32_t ppu_vm_size;
      static int s_d = 0;
      if (vm_base && s_d < 4) {
        s_d++;
        static int _idump = -1;
        if (_idump < 0) _idump = getenv("YDKJ_INSTDUMP") ? 1 : 0;
        /* Dump BOTH candidate instance addrs: the real one is 0x40009F00 (init arg);
         * 0x40009D00 was the old hardcoded guess. See which libsre actually populated. */
        if (_idump) {
          for (uint32_t _ia = 0x40009D00; _ia <= 0x40009F00; _ia += 0x200) {
            if (ppu_vm_size && (uint64_t)_ia + 0xA0u > (uint64_t)ppu_vm_size) {
                fprintf(stderr, "[INSTDUMP] group_start id=0x%X CellSpurs@0x%08X is past "
                        "the mapped guest range (0x%08X), not read\n", id, _ia, ppu_vm_size);
                continue;
            }
            const uint8_t* in = vm_base + _ia;
            fprintf(stderr, "[INSTDUMP] group_start id=0x%X CellSpurs@0x%08X (0x140 bytes):\n", id, _ia);
            for (int row=0; row<10; row++){
                fprintf(stderr, "  +0x%03X:", row*16);
                for (int i=0;i<4;i++){ int o=row*16+i*4; uint32_t w=((uint32_t)in[o]<<24)|((uint32_t)in[o+1]<<16)|((uint32_t)in[o+2]<<8)|in[o+3]; fprintf(stderr," %08X",w);}
                fprintf(stderr, "\n");
            }
          }
          fflush(stderr);
        }
        /* Arm a page-guard on the instance page so we catch the libsre function
         * that writes the CellSpurs struct (WWATCH misses memcpy/DMA writes).
         * Its own lever, so it still arms with the dump off; it protects a page
         * rather than reading one, and is a no-op away from Windows. */
        if (getenv("YDKJ_GUARD_INST")) { extern void ppu_guard_page(uint32_t); ppu_guard_page(0x40009D00); }
        fflush(stderr);
      } }

    /* For each thread in the group, look up a registered PPU fallback by
     * the thread's SPU image entry point. Threads with a fallback run on
     * a host thread (real concurrency, like real SPUs). Threads without
     * a fallback complete instantly with status 0.
     * group_join() blocks until all spawned host threads finish. */
    int spawned = 0;
    int instant = 0;
    int nofb    = 0;   /* subset of `instant` that had no fallback at all */
    for (uint32_t i = 0; i < g->num_threads && i < 8; i++) {
        uint32_t idx = g->thread_indices[i];
        if (idx >= MAX_SPU_THREADS) continue;
        spu_thread_t* t = &s_spu_threads[idx];
        if (!t->in_use) continue;

        /* Real SPU execution first. If the title registered lifted code for
         * this thread's image, the thread runs THAT -- on its own host thread,
         * as a real SPU would, with group_join waiting on it exactly as it
         * waits on a fallback thread. Images with no lifted code fall through
         * to the fallback and interpreter paths below, unchanged. */
        if (spu_lifted_thread_available(t->entry_point)) {
            if (!t->sctx) t->sctx = (spu_context*)calloc(1, sizeof(spu_context));
            if (t->sctx) {
                spu_lifted_thread_desc d;
                d.tid      = t->tid;
                d.group_id = id;
                d.entry    = t->entry_point;
                d.img_ea   = t->img_ea;
                d.image_id = spu_thread_image_id(t);
                for (int a = 0; a < 4; a++) d.args[a] = t->args[a];
                spu_lifted_thread_setup(t->sctx, &d);
                spu_host_thread_reap(t, !t->running);   /* a previous run's, if never joined */
                t->running = 1;
#ifdef _WIN32
                if (!t->finish_event)
                    t->finish_event = CreateEventA(NULL, TRUE, FALSE, NULL);
                else
                    ResetEvent(t->finish_event);
                t->host_thread = CreateThread(NULL, spu_host_stack_bytes(),
                                              spu_exec_thread_proc, t,
                                              STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
                t->host_live = t->host_thread != NULL;
#else
                pthread_mutex_init(&t->finish_event.mu, NULL);
                pthread_cond_init(&t->finish_event.cv, NULL);
                t->finish_event.done = 0;
                t->host_live = spu_spawn_host_thread(&t->host_thread, spu_exec_thread_proc, t) == 0;
#endif
                fprintf(stderr, "[SPU] group_start id=0x%X tid=0x%X entry=0x%08X "
                        "args=0x%08X -> LIFTED SPU execution (image %d, "
                        "r3=0x%08X%08X r4=0x%08X%08X r5=0x%08X%08X r6=0x%08X%08X)\n",
                        id, t->tid, t->entry_point, t->args_ea, t->sctx->image_id,
                        t->sctx->gpr[3]._u32[0], t->sctx->gpr[3]._u32[1],
                        t->sctx->gpr[4]._u32[0], t->sctx->gpr[4]._u32[1],
                        t->sctx->gpr[5]._u32[0], t->sctx->gpr[5]._u32[1],
                        t->sctx->gpr[6]._u32[0], t->sctx->gpr[6]._u32[1]);
                spawned++;
                continue;
            }
        }

        void* user = NULL;
        spu_ppu_fallback_fn fb = spu_lookup_ppu_fallback(t->entry_point, &user);
        /* No fallback by entry point -- ask the WORKLOAD registry, which is
         * keyed by the image's content fingerprint and is what
         * build_spu_workloads.py populates. The two registries have always both
         * existed; only the SPURS path consulted this one, so a title driving
         * plain SPU thread groups never ran a line of its lifted SPU code. */
        if (!fb && t->img_ea && vm_base) {
            extern int32_t spu_registry_fallback(uint32_t, uint32_t, uint32_t, void*);
            uint32_t src; uint64_t fp; int iid = 0, registered;
            const size_t isz = spu_thread_image(t, &src, &fp, &iid, &registered);
            if (isz) {
                if (registered) {
                    fb = spu_registry_fallback;
                    user = (void*)(uintptr_t)fp;
                    fprintf(stderr, "[SPU] thread tid=0x%X image @0x%08X (%u bytes) "
                            "matched lifted workload fp=0x%016llX image_id=%d\n",
                            t->tid, src, (unsigned)isz,
                            (unsigned long long)fp, iid);
                    /* Load the image into this thread's local store.
                     *
                     * Lifting supplies the INSTRUCTIONS, not the data: .data,
                     * .rodata, jump tables and the initial stack area all live
                     * in LS. The SPURS/workload dispatch paths call
                     * spu_elf_load_to_ls before running a job, but the raw
                     * sys_spu_thread_* path never did, and a title that starts a
                     * plain SPU thread group does not write LS itself. So the
                     * worker ran against 256 KB of zeroes: MultiStream's mixer
                     * managed ~12 lifted hops, touched no channel at all, and
                     * returned (branch to LS 0) without reaching its service
                     * loop.
                     *
                     * Once only, at group_start: re-running a parked worker
                     * (sys_spu_thread_write_spu_mb) must keep the local store it
                     * has built up, not reset it. */
                    { extern int spu_elf_load_to_ls(const uint8_t*, size_t,
                                                    uint8_t*, uint32_t*);
                      uint8_t* ls = spu_thread_get_local_store(t->tid);
                      uint32_t ls_entry = 0;
                      if (ls && spu_elf_load_to_ls(vm_base + src, isz, ls, &ls_entry))
                          fprintf(stderr, "[SPU] thread tid=0x%X local store loaded "
                                  "(entry 0x%05X)\n", t->tid, ls_entry);
                      else
                          fprintf(stderr, "[SPU] thread tid=0x%X LOCAL STORE LOAD FAILED "
                                  "-- worker will run against zeroes\n", t->tid);
                    }
                } else {
                    fprintf(stderr, "[SPU] thread tid=0x%X image @0x%08X (%u bytes) "
                            "fp=0x%016llX is NOT in the workload registry\n",
                            t->tid, src, (unsigned)isz, (unsigned long long)fp);
                }
            }
        }
        if (!fb && getenv("RD_SPU_INTERP") && t->img_ea) {
            /* No lifted fallback: interpret the image instead of instant-
             * completing. Additive + env-gated so it can't destabilize titles
             * that rely on a registered fallback. */
            fb = spu_interp_fallback;
            user = NULL;
        }
        if (!fb) {
            t->exit_status = 0;
            t->running = 0;
            instant++; nofb++;
            continue;
        }
        t->fb_handler = fb;
        t->fb_user    = user;
        spu_host_thread_reap(t, !t->running);   /* a previous run's, if never joined */
        t->running    = 1;
        /* Interpreted sim jobs are fire-and-forget compute (DMA in -> compute ->
         * DMA out -> stop) that don't block on PPU input mid-run. Running them on
         * an async host thread races the PPU's own use of the results (e.g. the
         * ducky's initShaders aborts nondeterministically). Run them SYNCHRONOUSLY
         * here so group_start returns only after the SPU has finished and written
         * its output -- deterministic, and matches how the PPU expects to consume
         * the results right after start/join. (RD_SPU_INTERP_ASYNC forces the old
         * async path if a job ever needs to overlap with the PPU.) */
        /* Raw persistent workers run synchronously too. park_on_empty_inmbox
         * exists so such a worker does its full init + ready handshake and then
         * PARKS at its first idle mailbox poll -- the whole point being that no
         * async host thread races the PPU. Spawning one anyway meant the
         * group_start run and a write_spu_mb re-run competed for the same
         * mailbox word: one run consumed it, the other polled an empty box and
         * parked, and which got it varied run to run. */
        if (fb == spu_interp_fallback && !getenv("RD_SPU_INTERP_ASYNC")) {
            t->exit_status = fb(t->tid, t->args_ea, t->args_size, user);
            t->running = 0;
            instant++;
            continue;
        }
#ifdef _WIN32
        /* Manual-reset event so multiple group_join callers all see "set" */
        if (!t->finish_event)
            t->finish_event = CreateEventA(NULL, TRUE, FALSE, NULL);
        else
            ResetEvent(t->finish_event);
        t->host_thread = CreateThread(NULL, spu_host_stack_bytes(),
                                      spu_fallback_thread_proc, t,
                                      STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        t->host_live = t->host_thread != NULL;
#else
        pthread_mutex_init(&t->finish_event.mu, NULL);
        pthread_cond_init(&t->finish_event.cv, NULL);
        t->finish_event.done = 0;
        t->host_live = spu_spawn_host_thread(&t->host_thread, spu_fallback_thread_proc, t) == 0;
#endif
        /* Start handshake for a persistent worker: do not let group_start
         * return until the worker has published its live context.
         *
         * Without this the PPU can call sys_spu_thread_write_spu_mb before the
         * freshly spawned host thread has reached spu_thread_publish_ctx, see a
         * null live_ctx, and take the re-run-from-entry fallback -- which
         * restarts init and consumes the command as a startup parameter. The
         * race is genuinely tight: it only stayed hidden while the mailbox path
         * was logging every write, because the fprintf/fflush was slowing the
         * PPU down enough for the worker to win. spu_raw.c gates on a `started`
         * flag for the same reason.
         *
         * Bounded, so a worker that dies during init cannot hang group_start. */
        if (fb == spu_registry_fallback) {
            for (int spin = 0; spin < 2000 && !t->live_ctx && t->running; spin++)
#ifdef _WIN32
                Sleep(1);
#else
                { struct timespec ts = {0, 1000000}; nanosleep(&ts, 0); }
#endif
            if (!t->live_ctx)
                fprintf(stderr, "[SPU] group_start tid=0x%X: worker never published "
                        "a context -- mailbox writes will fall back to re-runs\n",
                        t->tid);
        }
        fprintf(stderr, "[SPU] group_start id=0x%X tid=0x%X entry=0x%08X args=0x%08X -> spawned host thread\n",
                id, t->tid, t->entry_point, t->args_ea);
        spawned++;
    }

    if (spawned == 0) {
        g->state = SPU_GROUP_STATE_STOPPED;
        g->cause = SPU_GROUP_CAUSE_ALL_THREADS_EXIT;
        g->exit_status = 0;
        /* `instant` counts BOTH no-fallback threads and threads that ran to
         * completion synchronously (the interpreter path). Reporting "no
         * fallback" whenever spawned==0 hid a perfectly working interpreted
         * run -- say which it actually was. */
        fprintf(stderr, "[SPU] group_start id=0x%X (%u thread(s), none spawned: %d ran synchronously, %d had no fallback)\n",
                id, g->num_threads, instant - nofb, nofb);
    } else {
        fprintf(stderr, "[SPU] group_start id=0x%X (%d host threads running, %d instant)\n",
                id, spawned, instant);
    }
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_group_join(id, *cause, *status) */
static int64_t sys_spu_thread_group_join_handler(ppu_context* ctx)
{
    uint32_t id         = (uint32_t)ctx->gpr[3];
    uint32_t cause_ea   = (uint32_t)ctx->gpr[4];
    uint32_t status_ea  = (uint32_t)ctx->gpr[5];

    spu_group_t* g = spu_find_group(id);
    if (!g) {
        /* Unknown group id — Sony returns CELL_ESRCH but we've seen
         * games probe with stale IDs, so be lenient and fake a success. */
        vm_write_be32(cause_ea,  SPU_GROUP_CAUSE_ALL_THREADS_EXIT);
        vm_write_be32(status_ea, 0);
        fprintf(stderr, "[SPU] group_join id=0x%X (unknown, faked ok)\n", id);
        fflush(stderr);
        ctx->gpr[3] = 0;
        return 0;
    }
    /* If the group was never started, mark it stopped so a subsequent
     * destroy doesn't trip a "still running" check. */
    if (g->state == SPU_GROUP_STATE_INITIALIZED ||
        g->state == SPU_GROUP_STATE_READY) {
        g->state = SPU_GROUP_STATE_STOPPED;
    }

    /* Wait for any host-thread fallbacks to finish, then collect the
     * worst exit status. Real SPU group_join is a blocking syscall —
     * games rely on it to know all SPU work is done before reading
     * back results. */
    if (g->state == SPU_GROUP_STATE_RUNNING) {
        int32_t worst = 0;
        for (int i = 0; i < 8 && i < (int)g->num_threads; i++) {
            uint32_t idx = g->thread_indices[i];
            if (idx >= MAX_SPU_THREADS) continue;
            spu_thread_t* t = &s_spu_threads[idx];
            if (!t->in_use) continue;
            if (t->running) {
#ifdef _WIN32
                if (t->finish_event)
                    WaitForSingleObject(t->finish_event, INFINITE);
#else
                pthread_mutex_lock(&t->finish_event.mu);
                while (!t->finish_event.done)
                    pthread_cond_wait(&t->finish_event.cv, &t->finish_event.mu);
                pthread_mutex_unlock(&t->finish_event.mu);
#endif
            }
            spu_host_thread_reap(t, 1);   /* finished before the join or just now */
            if (t->exit_status < worst) worst = t->exit_status;
        }
        /* ALL_THREADS_EXIT is only the DEFAULT. A thread that stopped on
         * the SPU-side sys_spu_thread_group_exit already recorded GROUP_EXIT
         * and the status it asked for, and a terminate recorded TERMINATED;
         * overwriting either made a group the guest deliberately exited
         * indistinguishable from one whose threads merely ran out. Cause 0 is
         * the unset sentinel (GROUP_EXIT=1, ALL_THREADS_EXIT=2, TERMINATED=4). */
        if (g->cause != SPU_GROUP_CAUSE_GROUP_EXIT &&
            g->cause != SPU_GROUP_CAUSE_TERMINATED) {
            g->cause       = SPU_GROUP_CAUSE_ALL_THREADS_EXIT;
            g->exit_status = worst;
        }
        g->state       = SPU_GROUP_STATE_STOPPED;
    }

    /* Notify any connected event queue. Real PS3 sends a SYS_SPU_THREAD_GROUP
     * event with type-specific data; we collapse to a "group stopped" tag
     * (data1 = group_id, data2 = exit_status, data3 = cause). PPU code
     * blocked in sys_event_queue_receive on this queue wakes up here. */
    if (g->event_queue_id) {
        sys_event_queue_push_by_id(g->event_queue_id,
                                   (uint64_t)g->id,
                                   (uint64_t)(int64_t)g->exit_status,
                                   (uint64_t)g->cause,
                                   0);
    }

    fprintf(stderr, "[SPU] group_join id=0x%X cause=%u status=%d (event_queue=0x%X)\n",
            id, g->cause, g->exit_status, g->event_queue_id);
    fflush(stderr);
    /* lv2 joins first and then returns CELL_EFAULT, writing nothing, when
     * either output pointer is NULL. libsre's SPURS handler thread joins its
     * kernel group with (NULL, NULL) and asserts that the result is EFAULT. */
    if (!cause_ea || !status_ea) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_EFAULT;
        return (int64_t)(int32_t)CELL_EFAULT;
    }
    vm_write_be32(cause_ea,  g->cause);
    vm_write_be32(status_ea, (uint32_t)g->exit_status);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_group_destroy(id) */
static int64_t sys_spu_thread_group_destroy_handler(ppu_context* ctx)
{
    uint32_t id = (uint32_t)ctx->gpr[3];
    /* EXPERIMENT (YDKJ_KEEPGROUP): libsre rolls back the SPURS kernel group during
     * cellSpursInitialize (the handler asserts the SPU side is dead). Skip the
     * destroy so the group + threads survive, to see whether libsre then proceeds
     * (group_start) or just re-asserts. Logs the caller for diagnosis. */
    if (getenv("YDKJ_KEEPGROUP") && id == 0x1000) {
        fprintf(stderr, "[SPU] group_destroy id=0x%X SKIPPED (YDKJ_KEEPGROUP) caller_lr=0x%08X cia=0x%08X r1=0x%08X r2=0x%08X\n",
                id, (uint32_t)ctx->lr, (uint32_t)ctx->cia, (uint32_t)ctx->gpr[1], (uint32_t)ctx->gpr[2]);
        { extern void ppu_dump_guest_stack(ppu_context*, const char*); ppu_dump_guest_stack(ctx, "group_destroy-caller"); }
        fflush(stderr);
        ctx->gpr[3] = 0;
        return 0;
    }
    spu_group_t* g = spu_find_group(id);
    if (g) {
        /* A thread still running on its host thread owns its context and local
         * store, so freeing them below is a use-after-free inside that thread.
         * lv2 refuses to destroy a group that has not stopped (CELL_EBUSY). A
         * middleware shutdown commonly writes its "quit" word to a signal
         * register and destroys the group straight away without a join, so give
         * running threads a moment to see it and stop; if one is still running,
         * refuse and free nothing. Only threads that own memory freed below
         * count (a lifted context or a local store). */
        int busy = 0;
        const uint64_t t0 = GetTickCount64();   /* wall time: Sleep(1) can be a 15.6 ms tick */
        for (;;) {
            busy = 0;
            for (int i = 0; i < 8 && i < (int)g->num_threads; i++) {
                uint32_t idx = g->thread_indices[i];
                if (idx < MAX_SPU_THREADS && s_spu_threads[idx].in_use &&
                    *(volatile int*)&s_spu_threads[idx].running &&
                    (s_spu_threads[idx].sctx || s_spu_threads[idx].local_store))
                    busy = 1;
            }
            if (!busy || GetTickCount64() - t0 >= 250) break;
            Sleep(1);
        }
        if (busy) {
            fprintf(stderr, "[SPU] group_destroy id=0x%X: a thread is still running "
                            "-> CELL_EBUSY (nothing freed)\n", id);
            fflush(stderr);
            ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_EBUSY;
            return (int64_t)ctx->gpr[3];
        }
        for (int i = 0; i < 8 && i < (int)g->num_threads; i++) {
            uint32_t idx = g->thread_indices[i];
            if (idx < MAX_SPU_THREADS) {
                spu_thread_t* t = &s_spu_threads[idx];
                spu_host_thread_reap(t, !t->running);
#ifdef _WIN32
                if (t->finish_event && !t->running) {
                    CloseHandle(t->finish_event);
                    t->finish_event = NULL;
                }
#endif
                if (t->local_store) {
                    free(t->local_store);
                    t->local_store = NULL;
                }
                if (t->sctx) {
                    free(t->sctx);
                    t->sctx = NULL;
                }
                t->in_use = 0;
            }
        }
        g->in_use = 0;
    }
    fprintf(stderr, "[SPU] group_destroy id=0x%X  caller_lr=0x%08X cia=0x%08X r3..r6=%08X %08X %08X %08X\n",
            id, (uint32_t)ctx->lr, (uint32_t)ctx->cia,
            (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4],
            (uint32_t)ctx->gpr[5], (uint32_t)ctx->gpr[6]);
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_group_terminate(id, exit_status) */
static int64_t sys_spu_thread_group_terminate_handler(ppu_context* ctx)
{
    uint32_t id     = (uint32_t)ctx->gpr[3];
    int32_t  status = (int32_t)ctx->gpr[4];
    spu_group_t* g = spu_find_group(id);
    int left = 0;
    if (g) {
        g->state = SPU_GROUP_STATE_STOPPED;
        g->cause = SPU_GROUP_CAUSE_TERMINATED;
        g->exit_status = status;
        /* lv2 stops every thread of the group before this returns. Only
         * marking the group stopped left a lifted worker running on its host
         * thread -- the FMOD mixer, idle in sys_spu_thread_receive_event --
         * so the destroy that follows refused with EBUSY and the middleware
         * restarted on top of a group that never went away. Ask each live
         * lifted context to stop (it halts at its next channel operation or
         * receive slice) and wait for the host threads to leave. A thread
         * running its own image keeps its context in sctx (group_start's
         * LIFTED path; the FMOD mixer runs there), a registry worker publishes
         * a stack context as live_ctx. Fallback handlers with neither are left
         * as they were. */
        extern void spu_ch_wake(spu_context* ctx);
        for (int i = 0; i < 8 && i < (int)g->num_threads; i++) {
            uint32_t idx = g->thread_indices[i];
            if (idx >= MAX_SPU_THREADS) continue;
            spu_thread_t* t = &s_spu_threads[idx];
            spu_context* lc = t->live_ctx ? (spu_context*)t->live_ctx : t->sctx;
            if (t->in_use && t->running && lc) {
                lc->stop_request = 1;
                spu_ch_wake(lc);
            }
        }
        const uint64_t t0 = GetTickCount64();
        for (;;) {
            left = 0;
            for (int i = 0; i < 8 && i < (int)g->num_threads; i++) {
                uint32_t idx = g->thread_indices[i];
                if (idx < MAX_SPU_THREADS && s_spu_threads[idx].in_use &&
                    *(volatile int*)&s_spu_threads[idx].running &&
                    (s_spu_threads[idx].live_ctx || s_spu_threads[idx].sctx))
                    left++;
            }
            if (!left || GetTickCount64() - t0 >= 1000) break;
            Sleep(1);
        }
    }
    fprintf(stderr, "[SPU] group_terminate id=0x%X status=%d%s\n", id, status,
            left ? " (a thread did not stop)" : "");
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_get_exit_status(tid, *status)
 * Real PS3: returns CELL_ESRCH for unknown tid, CELL_ESTAT if thread is
 * still running (caller should join the group first), otherwise 0 with
 * the exit code written through. */
static int64_t sys_spu_thread_get_exit_status_handler(ppu_context* ctx)
{
    uint32_t tid       = (uint32_t)ctx->gpr[3];
    uint32_t status_ea = (uint32_t)ctx->gpr[4];
    spu_thread_t* t = spu_find_thread(tid);
    if (!t) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010005; /* CELL_ESRCH */
        return (int64_t)ctx->gpr[3];
    }
    if (t->running) {
        /* Still in flight — Sony's behaviour. Games that want the exit code
         * synchronously should call group_join first. */
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_ESTAT;   /* was 0x80010003 = ENOSYS */
        return (int64_t)ctx->gpr[3];
    }
    vm_write_be32(status_ea, (uint32_t)t->exit_status);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_set_argument(tid, arg_ea) — doesn't affect us, log only */
static int64_t sys_spu_thread_set_argument_handler(ppu_context* ctx)
{
    uint32_t tid    = (uint32_t)ctx->gpr[3];
    uint32_t arg_ea = (uint32_t)ctx->gpr[4];

    /* Update the per-thread args pointer so any registered PPU fallback
     * picks it up at sys_spu_thread_group_start time. The shape of the
     * struct at arg_ea is whatever the game registered for — typically
     * a packed (arg1,arg2,arg3,arg4) tuple of 4 u64s on real SPUs. */
    spu_thread_t* t = spu_find_thread(tid);
    if (t) {
        t->args_ea = arg_ea;
        for (int a = 0; a < 4; a++) {     /* lv2 copy semantics, as above */
            uint64_t hi = arg_ea ? vm_read_be32(arg_ea + (uint32_t)a * 8)     : 0;
            uint64_t lo = arg_ea ? vm_read_be32(arg_ea + (uint32_t)a * 8 + 4) : 0;
            t->args[a] = (hi << 32) | lo;
        }
    }

    fprintf(stderr, "[SPU] thread_set_argument tid=0x%X arg=0x%08X\n",
            tid, arg_ea);
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_write_spu_mb(spu_thread_id, value) -- PPU -> SPU inbound mailbox.
 *
 * This was the ONLY SPU-thread syscall left unregistered, so it fell through to
 * the generic stub and the word was silently dropped. The outbound (SPU -> PPU)
 * direction was already implemented, which made the gap easy to miss: everything
 * looked wired up until a title actually pushed a command.
 *
 * A raw SPU thread is a persistent worker. Ours does not stay resident between
 * commands -- it parks (halts) at its idle mailbox poll and its local store is
 * saved -- so "write the mailbox" is delivered by re-running the worker with the
 * word pre-loaded, which is the same shape the interpreter path already uses for
 * per-frame work descriptors. Run it SYNCHRONOUSLY: the caller's very next move
 * is normally sys_event_queue_receive on the queue this worker replies to, and a
 * host thread racing that is how completion events get lost.
 *
 * Rampage World Tour hands its MultiStream mixer work exactly this way, then
 * blocks on event queue 2 for the reply.
 *
 * ponytail: re-runs the worker from its ENTRY rather than resuming where it
 * parked -- local store persists, registers do not. Fine for a worker whose init
 * is idempotent (MultiStream's is). A worker that carries live state in
 * registers across an idle-park would need the context saved at the park and
 * restored here instead. */
static int64_t sys_spu_thread_write_spu_mb_handler(ppu_context* ctx)
{
    uint32_t tid = (uint32_t)ctx->gpr[3];
    uint32_t val = (uint32_t)ctx->gpr[4];

    spu_thread_t* t = spu_find_thread(tid);
    if (!t) {
        /* Not the guest's error -- ours. Our SPU threads are not resident:
         * a group whose work runs on the interpreter reports "1 ran
         * synchronously" and is gone by the time the PPU writes to it, so a
         * lookup the title is entitled to expect to succeed fails here.
         *
         * Before this syscall was implemented it fell through to the generic
         * stub, which returns CELL_OK, and every title carried on. A hard
         * failure instead turns our gap into the title's crash: Rubber
         * Ducky's spu_printf_handler calls this with the printf port 0x3F,
         * gets the error, and calls sys_ppu_thread_exit -- taking the scene
         * load, the shaders and every draw with it. It rendered a complete
         * bathroom before this landed and drew nothing after.
         *
         * So keep the contract every port was built against, and be loud
         * about it rather than silent.
         * ponytail: reports success for a word it could not deliver. The
         * real fix is resident SPU threads, or a printf port that resolves
         * to its thread; this is the floor until one of those exists. */
        static int warned = 0;
        if (PS3_LOG_FIRST(warned, 8)) {
            fprintf(stderr, "[SPU] write_spu_mb: thread 0x%X not found -- "
                            "dropping the word and reporting CELL_OK, as the "
                            "unimplemented stub did\n", tid);
            fflush(stderr);
        }
        ctx->gpr[3] = CELL_OK;
        return CELL_OK;
    }

    /* Preferred path: the worker is alive and blocked in rdch on its own host
     * thread. Write its mailbox and wake it, so it resumes exactly where it was
     * with its registers intact. */
    if (t->live_ctx || t->sctx) {
        extern void spu_ch_wake(spu_context* c);
        spu_context* c = t->live_ctx ? (spu_context*)t->live_ctx : t->sctx;

        /* Back-pressure. The inbound mailbox is a single slot and
         * spu_channel_write overwrites unconditionally, so a PPU thread writing
         * faster than the worker drains silently destroyed commands: this title
         * managed 42,562 writes against 32 replies. Hardware reports a FULL
         * mailbox instead and the caller retries -- which the game already does,
         * in exactly the tight loop that made the flood visible. Report busy and
         * drop nothing.
         *
         * Still wake the worker: it is the only thing that can drain the slot,
         * and a missed wake here would turn back-pressure into a livelock. */
        /* Full mailbox: WAIT for the worker to drain it, do not reject.
         *
         * The slot is single-entry and spu_channel_write overwrites, so a write
         * arriving while the previous command is unread would destroy it. The
         * first attempt at fixing that returned CELL_EBUSY, on the theory that
         * the caller retries -- and one code path does, spinning thousands of
         * times and burning CPU the renderer needs. But another path does NOT
         * retry: it writes once, takes the error as "sent", and goes straight to
         * sys_event_queue_receive. That deadlocks outright -- the worker waits
         * for a command that was refused while the PPU waits for its reply.
         *
         * Waiting fixes both: no command is ever dropped, and a PPU thread that
         * would otherwise spin sleeps instead. Real hardware has a 4-deep inbox,
         * so this blocks far more often than it should -- a proper FIFO would be
         * the faithful fix.
         *
         * ponytail: bounded 250 ms so a wedged worker degrades to the old EBUSY
         * instead of hanging the PPU thread forever. */
        if (spu_channel_has_data(&c->ch_in_mbox)) {
            spu_ch_wake(c);                       /* only it can drain the slot */
            int waited = 0;
            while (spu_channel_has_data(&c->ch_in_mbox) && waited < 250) {
#ifdef _WIN32
                Sleep(1);
#else
                { struct timespec ts = {0, 1000000}; nanosleep(&ts, 0); }
#endif
                waited++;
            }
            if (spu_channel_has_data(&c->ch_in_mbox)) {
                static int _n = 0;
                if (PS3_LOG_FIRST(_n, 8))
                    fprintf(stderr, "[SPU] write_spu_mb tid=0x%X val=0x%08X -> BUSY after "
                            "%d ms (mailbox still holds 0x%08X)\n",
                            tid, val, waited, c->ch_in_mbox.value);
                ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_EBUSY;
                return (int64_t)(int32_t)CELL_EBUSY;
            }
            { static int _n = 0;
              if (PS3_LOG_FIRST(_n, 8))
                  fprintf(stderr, "[SPU] write_spu_mb tid=0x%X: waited %d ms for the "
                          "mailbox to drain\n", tid, waited); }
        }

        { static int _n = 0;
          if (PS3_LOG_FIRST(_n, 32))
              fprintf(stderr, "[SPU] write_spu_mb tid=0x%X val=0x%08X -> live worker\n",
                      tid, val); }
        spu_channel_write(&c->ch_in_mbox, val);
        spu_ch_wake(c);
        ctx->gpr[3] = 0;
        return 0;
    }

    /* Fallback: no run in flight (the worker finished). Queue the word and
     * re-run it from its entry with the value pre-loaded. */
    t->pending_inmbox = val;
    fprintf(stderr, "[SPU] write_spu_mb tid=0x%X val=0x%08X%s\n", tid, val,
            t->fb_handler ? " -> re-running worker" : " (no fallback: queued only)");
    fflush(stderr);

    if (t->fb_handler)
        t->exit_status = t->fb_handler(t->tid, t->args_ea, t->args_size, t->fb_user);

    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_group_connect_event(group_id, queue_id, event_type)
 *
 * Bind a lifecycle SYS_EVENT queue to the group; we record queue_id so
 * group_join can push a completion event. Sony's docs distinguish event
 * types (group state changes vs SPU-emitted user events) but we collapse
 * them into "the queue gets notified when the group transitions to
 * STOPPED" — sufficient for the common SPURS pattern. */
static int64_t sys_spu_thread_group_connect_event_handler(ppu_context* ctx)
{
    uint32_t group_id = (uint32_t)ctx->gpr[3];
    uint32_t queue_id = (uint32_t)ctx->gpr[4];
    spu_group_t* g = spu_find_group(group_id);
    if (!g) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010005; /* CELL_ESRCH */
        return (int64_t)ctx->gpr[3];
    }
    g->event_queue_id = queue_id;
    fprintf(stderr, "[SPU] group_connect_event group=0x%X queue=0x%X\n",
            group_id, queue_id);
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* User-event ports are independent of group lifecycle event connections. */
static SRWLOCK s_spu_port_lock = SRWLOCK_INIT;
/* Signalled (with s_spu_port_lock held) whenever a port gets bound, per thread or per group. */
static CONDITION_VARIABLE s_spu_port_bound = CONDITION_VARIABLE_INIT;
/* How long an SPU's user event waits for its port to be bound before it is answered with ENOTCONN. */
#define SPU_PORT_BIND_WAIT_MS 200u

/* The queue `port` of an SPU is bound to: a binding of the thread itself (sys_spu_thread_connect_event, `t`
 * may be NULL) wins over a group-wide one (sys_spu_thread_group_connect_event_all_threads). 0 if there is none.
 * Call with s_spu_port_lock held. */
static uint32_t spu_port_queue_locked(const spu_thread_t* t, uint32_t group_id, unsigned port)
{
    if (t) for (int i = 0; i < t->evt_bind_n; i++)
        if (t->evt_bind[i].spup == port) return t->evt_bind[i].queue;
    spu_group_t* g = group_id ? spu_find_group(group_id) : NULL;
    return g ? g->user_event_ports[port & 63] : 0;
}

static int64_t sys_spu_thread_group_connect_event_all_threads_handler(ppu_context* ctx)
{
    spu_group_t* g = spu_find_group((uint32_t)ctx->gpr[3]);
    uint64_t requested = ctx->gpr[5];
    uint32_t output = (uint32_t)ctx->gpr[6];
    uint32_t result = CELL_OK;
    if (!g) result = CELL_ESRCH;
    else if (!requested) result = CELL_EINVAL;
    else if (!output) result = CELL_EFAULT;
    else {
        result = CELL_EISCONN;
        AcquireSRWLockExclusive(&s_spu_port_lock);
        for (unsigned port = 0; port < 64; ++port) {
            if ((requested & (1ull << port)) && !g->user_event_ports[port]) {
                g->user_event_ports[port] = (uint32_t)ctx->gpr[4];
                vm_base[output] = (uint8_t)port;
                result = CELL_OK;
                WakeAllConditionVariable(&s_spu_port_bound);
                break;
            }
        }
        ReleaseSRWLockExclusive(&s_spu_port_lock);
    }
    ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)result;
    return (int64_t)(int32_t)result;
}

/* SPU_PRINTF_TEXT=1: what SPU code prints. spu_printf is a user event whose data
 * is the local-store address of its arguments, one per quadword, the format
 * first. The title's own handler reads them back by SPU thread id, which code
 * under SPURS does not have here, so its messages came out empty. */
static void spu_printf_text(const spu_context* spu, unsigned port, uint32_t value, uint32_t data)
{
    static int on = -1;
    if (on < 0) on = getenv("SPU_PRINTF_TEXT") ? 1 : 0;
    if (!on || (value & 0xFFFFFFu) || (data & 15u) || data > SPU_LS_SIZE - 128u) return;
    uint32_t arg[8];
    for (int i = 0; i < 8; i++) {
        const uint8_t* q = spu->ls + data + 16 * i;
        arg[i] = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
    }
    char text[2][200];
    for (int s = 0; s < 2; s++) {   /* the format, and the first argument if it is a string too */
        int n = 0;
        for (uint32_t a = arg[s]; a && a < SPU_LS_SIZE && n < 199; a++) {
            const uint8_t c = spu->ls[a];
            if (!c) break;
            if ((c < 32 || c > 126) && c != 9 && c != 10 && c != 13) { n = 0; break; }
            text[s][n++] = c < 32 ? ' ' : (char)c;
        }
        text[s][n] = 0;
    }
    if (!text[0][0]) return;
    fprintf(stderr, "[spu_printf] img=%d port=%u pc=0x%05X \"%s\" args %08X %08X %08X %08X %08X%s%s\n",
            spu->image_id, port, spu->pc & SPU_LS_MASK, text[0], arg[1], arg[2], arg[3], arg[4], arg[5],
            text[1][0] ? " first: " : "", text[1]);
}

/* The interrupt mailbox encodes send_event (0..63) or throw_event (64..127).
 * The preceding ordinary mailbox word is data, not a separate PPU event. */
static int spu_deliver_user_event(spu_context* spu, uint32_t value)
{
    unsigned code = value >> 24;
    /* No lv2 group: SPU code under SPURS. Only its user events route, through
     * the ports cellSpursAttachLv2EventQueue bound; the rest stays as it was. */
    extern uint32_t spurs_port_queue(uint32_t port);
    if (!spu->spu_group_id && (code >= 128 || !spurs_port_queue(code & 63))) {
        if (code < 128) { static int n; if (PS3_LOG_FIRST(n, 16))
            fprintf(stderr, "[spu-evt] SPURS user event on unbound port %u dropped (img=%d value=0x%08X)\n",
                    code & 63, spu->image_id, value); }
        return 0;
    }
    /* Task-exit handlers signal an LV2 flag, not an SPU user-event queue.
     * 128 acknowledges the result; 192 is the impatient, no-ack form. */
    if (code == 128 || code == 192) {
        uint32_t result = CELL_EINVAL;
        if (spu->ch_out_mbox.count) {
            uint32_t flag_id = spu_channel_read(&spu->ch_out_mbox);
            uint32_t bit = value & 0xFFFFFFu;
            if (bit < 64) {
                ppu_context call = {0};
                call.gpr[3] = flag_id;
                call.gpr[4] = 1ull << bit;
                result = (uint32_t)sys_event_flag_set(&call);
            }
        }
        if (code == 128) spu_channel_write(&spu->ch_in_mbox, result);
        return 1;
    }
    if (code >= 128) return 0;
    uint32_t result = CELL_EINVAL;
    if (spu->ch_out_mbox.count) {
        uint32_t data = spu_channel_read(&spu->ch_out_mbox);
        unsigned port = code & 63;
        uint32_t queue = 0;
        spu_printf_text(spu, port, value, data);
        /* The SPU thread starts running at group_start while the PPU is still on its way to the
         * sys_spu_thread_connect_event / ..._connect_event_all_threads call that follows it (a real SPU needs
         * far longer to boot than a lifted one), so a port that is not bound yet is waited for, up to
         * SPU_PORT_BIND_WAIT_MS, before the event is answered with ENOTCONN. Multistream's first request used
         * to fail that way and end its SPU program. */
        if (!spu->spu_group_id) {
            queue = spurs_port_queue(port);
        } else {
            const ULONGLONG deadline = GetTickCount64() + SPU_PORT_BIND_WAIT_MS;
            AcquireSRWLockExclusive(&s_spu_port_lock);
            for (;;) {
                const spu_thread_t* bt = spu_find_thread(spu->spu_id);
                if ((queue = spu_port_queue_locked(bt, spu->spu_group_id, port)) != 0) break;
                const ULONGLONG now = GetTickCount64();
                if (!bt || now >= deadline) break;               /* no such thread: nothing will bind it */
                SleepConditionVariableSRW(&s_spu_port_bound, &s_spu_port_lock, (DWORD)(deadline - now), 0);
            }
            ReleaseSRWLockExclusive(&s_spu_port_lock);
        }
        result = CELL_ENOTCONN;
        if (queue) {
            int rc = sys_event_queue_push_by_id(queue, 0xFFFFFFFF53505501ull,
                spu->spu_id, ((uint64_t)port << 32) | (value & 0xFFFFFFu), data);
            result = rc == 0 ? CELL_OK : CELL_EBUSY;
        }
    }
    if (code < 64) spu_channel_write(&spu->ch_in_mbox, result);
    return 1;
}

static int64_t sys_spu_thread_group_disconnect_event_handler(ppu_context* ctx)
{
    uint32_t group_id = (uint32_t)ctx->gpr[3];
    spu_group_t* g = spu_find_group(group_id);
    if (g) g->event_queue_id = 0;
    fprintf(stderr, "[SPU] group_disconnect_event group=0x%X\n", group_id);
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_connect_event(thread_id, eq_id, et) — bind an SPU thread's
 * interrupt events to a PPU event queue. Previously a no-op stub, so the SPU's
 * outbound interrupt mailbox had nowhere to deliver and PPU waiters on q=1/q=4
 * (cellSpurs SpursHdlr / AsyncLoad) blocked forever. Record the binding here;
 * the mailbox-delivery hook (below) uses it. */
static int64_t sys_spu_thread_connect_event_handler(ppu_context* ctx)
{
    uint32_t tid = (uint32_t)ctx->gpr[3];
    uint32_t eq  = (uint32_t)ctx->gpr[4];
    uint32_t et  = (uint32_t)ctx->gpr[5];
    spu_thread_t* t = spu_find_thread(tid);
    uint32_t spup = (uint32_t)ctx->gpr[6];
    if (t) {
        /* First binding stays the default for anything we cannot port-route. */
        if (!t->connected_queue) { t->connected_queue = eq; t->connect_spup = spup; }
        AcquireSRWLockExclusive(&s_spu_port_lock);
        int slot = -1;
        for (int i = 0; i < t->evt_bind_n; i++)
            if (t->evt_bind[i].spup == spup) { slot = i; break; }
        if (slot < 0 && t->evt_bind_n < 8) slot = t->evt_bind_n++;
        if (slot >= 0) { t->evt_bind[slot].spup = spup; t->evt_bind[slot].queue = eq; }
        WakeAllConditionVariable(&s_spu_port_bound);
        ReleaseSRWLockExclusive(&s_spu_port_lock);
    }
    fprintf(stderr, "[SPU] thread_connect_event tid=0x%X queue=0x%X et=0x%X spup=0x%X%s\n",
            tid, eq, et, (uint32_t)ctx->gpr[6], t ? "" : " (thread not found)");
    fflush(stderr);
    /* Nothing is bound for an unknown thread, so say so (ESRCH) instead of
     * CELL_OK. */
    ctx->gpr[3] = t ? 0 : (uint64_t)(int64_t)(int32_t)CELL_ESRCH;
    return (int64_t)ctx->gpr[3];
}

/* SPU -> PPU outbound mailbox delivery. Installed into spu_channels.c's
 * g_spu_out_mbox_hook; called when a (kernel/policy/task) SPU thread writes
 * WrOutMbox/WrOutIntrMbox. Route the value to the event queue bound to the SPU
 * thread (via connect_event) or its group, so a blocked PPU SpursHdlr/AsyncLoad
 * receive wakes. The event carries the mbox value in data1 so the handler can
 * dispatch on it. Only the interrupt mailbox (is_intr) raises a PPU event on
 * real hardware; the plain mailbox is PPU-polled, but we deliver both as events
 * here (harmless: a handler that doesn't expect data ignores it) gated so we
 * don't flood. */
extern int sys_event_queue_push_by_id(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t);
static void ydkj_spu_out_mbox_deliver(uint32_t group_id, uint32_t spu_id,
                                      int is_intr, uint32_t value)
{
    /* Find the queue: prefer the per-thread connect_event binding; fall back to
     * the group's connected queue. */
    uint32_t q = 0;
    spu_thread_t* t = spu_find_thread(spu_id);
    /* lv2 encodes the destination SPU PORT in the top byte of the word an SPU
     * sends to the PPU: MultiStream's completion word 0x2A000001 is port 0x2A,
     * which is the queue it bound with connect_event(..., spup=0x2A). Route on
     * that; only fall back to the default binding when the port is unknown (a
     * plain out-mailbox value is PPU-polled, not port-addressed). */
    if (t) {
        uint32_t port = (value >> 24) & 0xFF;
        AcquireSRWLockShared(&s_spu_port_lock);
        q = spu_port_queue_locked(t, 0, port);
        ReleaseSRWLockShared(&s_spu_port_lock);
    }
    if (!q && t && t->connected_queue) q = t->connected_queue;
    if (!q) { spu_group_t* g = spu_find_group(group_id); if (g) q = g->event_queue_id; }
    { static int s_d = 0; if (getenv("SPU_MBOXTRACE") && PS3_LOG_FIRST(s_d, 64))
        fprintf(stderr, "[SPU->PPU] deliver? spu=0x%X intr=%d val=0x%08X q=%u (thread %s)\n",
                spu_id, is_intr, value, q, t ? "found" : "MISSING"); }
    if (!q) return;
    /* SPURS SPU-event source convention: high word tags it as an SPU thread
     * event; data1 = the mailbox value. */
    sys_event_queue_push_by_id(q,
        ((uint64_t)spu_id << 32) | (is_intr ? 0x2u : 0x1u),
        (uint64_t)value, 0, 0);
    { static int s_w = 0; if (PS3_LOG_FIRST(s_w, 32))
        fprintf(stderr, "[SPU->PPU] mbox deliver spu=0x%X intr=%d val=0x%08X -> q=%u\n",
                spu_id, is_intr, value, q); }
}

/* SPU virtual local store. Real hardware: 256 KB per SPU. We allocate on
 * first read/write so the common case (group with no LS access) doesn't
 * waste 256 KB × num_threads. */
#define SPU_LS_SIZE  (256 * 1024)
static uint8_t* spu_thread_get_or_alloc_ls(spu_thread_t* t)
{
    if (!t) return NULL;
    /* A thread running lifted code owns its local store inside the SPU context,
     * and that is the store the SPU code reads and writes. Hand back the same
     * 256 KB so sys_spu_thread_read_ls sees what the SPU actually wrote instead
     * of a second, empty buffer. Nothing frees this one: the context owns it. */
    if (t->sctx) return t->sctx->ls;
    if (!t->local_store) {
        t->local_store = (uint8_t*)calloc(1, SPU_LS_SIZE);
    }
    return t->local_store;
}

/* sys_spu_thread_write_ls(tid, ls_offset, value, type)
 * Writes 1/2/4/8 bytes (per `type`: 1/2/4/8) into the SPU thread's LS
 * at ls_offset. Real PS3 sees this stored to the SPU's local memory; we
 * keep an independent per-thread buffer that the PPU and any registered
 * fallback can access via spu_thread_get_local_store(). */
static int64_t sys_spu_thread_write_ls_handler(ppu_context* ctx)
{
    uint32_t tid       = (uint32_t)ctx->gpr[3];
    uint32_t ls_offset = (uint32_t)ctx->gpr[4];
    uint64_t value     = (uint64_t)ctx->gpr[5];
    uint32_t type      = (uint32_t)ctx->gpr[6];
    spu_thread_t* t = spu_find_thread(tid);
    if (!t) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010005; /* CELL_ESRCH */
        return (int64_t)ctx->gpr[3];
    }
    if (ls_offset + type > SPU_LS_SIZE) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002; /* CELL_EINVAL */
        return (int64_t)ctx->gpr[3];
    }
    uint8_t* ls = spu_thread_get_or_alloc_ls(t);
    if (!ls) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010004; /* CELL_ENOMEM */
        return (int64_t)ctx->gpr[3];
    }
    /* Big-endian store, mirroring guest convention. */
    switch (type) {
    case 1: ls[ls_offset] = (uint8_t)value; break;
    case 2: ls[ls_offset+0] = (uint8_t)(value >> 8);
            ls[ls_offset+1] = (uint8_t)value; break;
    case 4: for (int i = 0; i < 4; i++)
                ls[ls_offset+i] = (uint8_t)(value >> ((3-i)*8));
            break;
    case 8: for (int i = 0; i < 8; i++)
                ls[ls_offset+i] = (uint8_t)(value >> ((7-i)*8));
            break;
    default:
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002;
        return (int64_t)ctx->gpr[3];
    }
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_read_ls(tid, ls_offset, *value_out, type) */
static int64_t sys_spu_thread_read_ls_handler(ppu_context* ctx)
{
    extern uint8_t* vm_base;
    uint32_t tid       = (uint32_t)ctx->gpr[3];
    uint32_t ls_offset = (uint32_t)ctx->gpr[4];
    uint32_t value_ea  = (uint32_t)ctx->gpr[5];
    uint32_t type      = (uint32_t)ctx->gpr[6];
    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_LSREAD_TRACE") ? 1 : 0;
      static int n = 0;
      if (s_t && PS3_LOG_FIRST(n, 12))
          { extern void ppu_guest_caller(char*, size_t);
            char who[64]; ppu_guest_caller(who, sizeof who);
            fprintf(stderr, "[spu-readls] tid=0x%08X off=0x%05X size=%u from %s\n",
                    tid, ls_offset, type, who); } }
    /* A SPURS job chain is polled by its CHAIN HANDLE, not an lv2 thread id.
     * This is the SPU PRINTF service: it reads a pointer from local store and
     * then walks a format string byte by byte (func_00250A8C). Without this
     * the lookup fails outright and the title reports
     * "failed to SPURS printf server". It is debug output, not the path any
     * query result travels. */
    { extern const uint8_t* spurs_job_ls_for_handle(uint32_t);
      const uint8_t* jls = spurs_job_ls_for_handle(tid);
      if (jls && value_ea && vm_base && ls_offset + type <= SPU_LS_SIZE) {
          uint64_t v = 0;
          for (uint32_t k = 0; k < type && k < 8; k++)
              v = (v << 8) | jls[ls_offset + k];
          for (int k = 0; k < 8; k++)
              vm_base[value_ea + k] = (uint8_t)(v >> (56 - 8 * k));
          { static int s_t = -1; if (s_t < 0) s_t = getenv("SPU_LSREAD_TRACE") ? 1 : 0;
            static int n = 0;
            if (s_t && PS3_LOG_FIRST(n, 8))
                fprintf(stderr, "[spu-readls] chain 0x%08X off=0x%05X -> 0x%llX\n",
                        tid, ls_offset, (unsigned long long)v); }
          ctx->gpr[3] = 0;
          return 0;
      } }
    spu_thread_t* t = spu_find_thread(tid);
    if (!t || !value_ea || !vm_base) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010005; /* CELL_ESRCH */
        return (int64_t)ctx->gpr[3];
    }
    if (ls_offset + type > SPU_LS_SIZE) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002;
        return (int64_t)ctx->gpr[3];
    }
    uint8_t* ls = spu_thread_get_or_alloc_ls(t);
    if (!ls) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010004;
        return (int64_t)ctx->gpr[3];
    }
    /* Big-endian load → write to guest as 8 bytes (always); the syscall
     * is documented to write a u64 with the value zero-extended in the
     * high bits. */
    uint64_t value = 0;
    switch (type) {
    case 1: value = ls[ls_offset]; break;
    case 2: value = ((uint64_t)ls[ls_offset] << 8) | ls[ls_offset+1]; break;
    case 4:
        for (int i = 0; i < 4; i++)
            value = (value << 8) | ls[ls_offset+i];
        break;
    case 8:
        for (int i = 0; i < 8; i++)
            value = (value << 8) | ls[ls_offset+i];
        break;
    default:
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002;
        return (int64_t)ctx->gpr[3];
    }
    /* Write 8-byte BE value to guest. */
    uint8_t* p = vm_base + value_ea;
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(value >> ((7-i)*8));
    ctx->gpr[3] = 0;
    return 0;
}

/* Public: get the local-store buffer for a SPU thread (for use by
 * PPU-fallback handlers). Allocates on demand. */
uint8_t* spu_thread_get_local_store(uint32_t tid)
{
    return spu_thread_get_or_alloc_ls(spu_find_thread(tid));
}

uint32_t spu_thread_local_store_size(void) { return SPU_LS_SIZE; }

/* Public: parent group of a SPU thread (0 if unknown). The lifted-run options
 * carry it so an outbound mailbox word can be routed back to the right queue. */
uint32_t spu_thread_get_group_id(uint32_t tid)
{
    spu_thread_t* t = spu_find_thread(tid);
    return t ? t->group_id : 0;
}

/* Published by the lifted runner for the lifetime of a worker's run. */
void spu_thread_publish_ctx(uint32_t tid, void* c)
{
    spu_thread_t* t = spu_find_thread(tid);
    if (t) t->live_ctx = c;
}

/* Public: consume the pending inbound-mailbox command for a SPU thread, if any.
 * Read-and-clear: one PPU write is delivered to exactly one SPU run. */
uint32_t spu_thread_take_pending_inmbox(uint32_t tid)
{
    spu_thread_t* t = spu_find_thread(tid);
    if (!t) return 0;
    uint32_t v = t->pending_inmbox;
    t->pending_inmbox = 0;
    return v;
}

static uint16_t vm_read_be16(uint32_t a)
{
    extern uint8_t* vm_base;
    if (!vm_base || !a) return 0;
    const uint8_t* p = vm_base + a;
    return (uint16_t)((p[0] << 8) | p[1]);
}

/* sys_spu_image_import(sys_spu_image_t* img, const void* src, uint32_t type)
 * (Lv2 System Call & Library Reference, p.108). Parse the SPU ELF at `src`
 * (guest memory) and fill the image-management struct so the entry point and
 * segment table are real -- previously this zeroed the struct, so every SPU
 * thread came up with entry=0, matched no fallback, and "instantly completed"
 * (cellmark's SPU benchmarks read 0 as a result).
 *
 * sys_spu_image  { u32 type; u32 entry_point; sys_spu_segment* segs; int nsegs; }
 * sys_spu_segment{ int type; u32 ls_start; int size; u64 src_pa; }  (0x18, src@0x10)
 * PT_LOAD -> COPY segment (src_pa = src + p_offset); a memsz>filesz tail -> a
 * FILL(0) segment, exactly as the SDK counts them. */
static int64_t sys_spu_image_import_handler(ppu_context* ctx)
{
    extern uint8_t* vm_base;
    uint32_t img_ea = (uint32_t)ctx->gpr[3];
    uint32_t src_ea = (uint32_t)ctx->gpr[4];
    uint32_t itype  = (uint32_t)ctx->gpr[5];   /* PROTECT(0) / DIRECT(1) */
    (void)itype;

    if (!img_ea || !src_ea || !vm_base) {
        if (img_ea && vm_base) memset(vm_base + img_ea, 0, 16);
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_EFAULT;    /* was -14, a host errno */
        return (int64_t)ctx->gpr[3];
    }

    /* Validate SPU ELF32 (big-endian) magic. */
    const uint8_t* e = vm_base + src_ea;
    if (!(e[0] == 0x7F && e[1] == 'E' && e[2] == 'L' && e[3] == 'F')) {
        memset(vm_base + img_ea, 0, 16);
        fprintf(stderr, "[SPU] image_import img=0x%08X src=0x%08X -- not an ELF\n", img_ea, src_ea);
        fflush(stderr);
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_ENOEXEC;   /* was -8, a host errno */
        return (int64_t)ctx->gpr[3];
    }

    uint32_t entry   = vm_read_be32(src_ea + 0x18);
    /* A raw SPU is started by an MMIO store, not a syscall, so this import is the
     * last chance to identify the image by content. Fingerprint it here and the
     * raw-SPU layer resolves the lifted entry from the same workload registry
     * SPURS jobs use (runtime/spu/spu_raw.c). No-op for a SPU-thread image. */
    spu_raw_note_image(src_ea, entry);
    uint32_t phoff   = vm_read_be32(src_ea + 0x1C);
    uint16_t phentsz = vm_read_be16(src_ea + 0x2A);
    uint16_t phnum   = vm_read_be16(src_ea + 0x2C);
    if (phentsz == 0) phentsz = 0x20;

    /* Build the segment array in a dedicated guest scratch region (below the
     * TLS block at 0x0E000000). SPU images allow at most 32 segments. */
    static uint32_t s_spu_seg_bump = 0x0D000000u;
    uint32_t segs_ea = s_spu_seg_bump;
    int nsegs = 0;

    for (uint16_t i = 0; i < phnum && nsegs < 32; i++) {
        uint32_t ph = phoff + (uint32_t)i * phentsz;
        if (vm_read_be32(src_ea + ph + 0x00) != 1) continue;   /* PT_LOAD */
        uint32_t p_off = vm_read_be32(src_ea + ph + 0x04);
        uint32_t p_va  = vm_read_be32(src_ea + ph + 0x08);
        uint32_t p_fsz = vm_read_be32(src_ea + ph + 0x10);
        uint32_t p_msz = vm_read_be32(src_ea + ph + 0x14);

        uint32_t seg = segs_ea + (uint32_t)nsegs * 0x18;        /* COPY */
        vm_write_be32(seg + 0x00, 1);                           /* SYS_SPU_SEGMENT_TYPE_COPY */
        vm_write_be32(seg + 0x04, p_va);                        /* ls_start   */
        vm_write_be32(seg + 0x08, p_fsz);                       /* size       */
        /* sys_spu_segment.src is a u32 EA at +0x10 (not a BE u64 hi/lo pair):
         * LBP's FMOD overlay loader reads read32(seg+0x10) as the DMA source,
         * so the address must sit at +0x10. Putting it at +0x14 (as a u64 lo)
         * left +0x10 zero -> overlays DMA'd from NULL -> empty LS -> unresolved
         * branch. +0x14 kept = addr too, harmless for any u64-lo reader. */
        vm_write_be32(seg + 0x10, src_ea + p_off);              /* src EA (@+0x10) */
        vm_write_be32(seg + 0x14, src_ea + p_off);
        nsegs++;

        if (p_msz > p_fsz && nsegs < 32) {                      /* BSS tail -> FILL 0 */
            seg = segs_ea + (uint32_t)nsegs * 0x18;
            vm_write_be32(seg + 0x00, 2);                       /* SYS_SPU_SEGMENT_TYPE_FILL */
            vm_write_be32(seg + 0x04, p_va + p_fsz);            /* ls_start */
            vm_write_be32(seg + 0x08, p_msz - p_fsz);           /* size     */
            vm_write_be32(seg + 0x10, 0);                       /* value    */
            vm_write_be32(seg + 0x14, 0);
            nsegs++;
        }
    }
    s_spu_seg_bump += (uint32_t)nsegs * 0x18;
    if (s_spu_seg_bump >= 0x0E000000u) s_spu_seg_bump = 0x0D000000u;  /* wrap */

    vm_write_be32(img_ea + 0x00, 0);        /* type = SYS_SPU_IMAGE_TYPE_USER */
    vm_write_be32(img_ea + 0x04, entry);    /* entry_point */
    vm_write_be32(img_ea + 0x08, nsegs ? segs_ea : 0);  /* segs (guest EA) */
    vm_write_be32(img_ea + 0x0C, (uint32_t)nsegs);

    fprintf(stderr, "[SPU] image_import img=0x%08X src=0x%08X -> entry=0x%05X nsegs=%d\n",
            img_ea, src_ea, entry, nsegs);
    /* SPU_DUMP_IMPORT=<dir>: save each unique imported ELF (FMOD's runtime-
     * materialized SPU overlay plugins) so they can be lifted + registered.
     * Extent = max(p_off+p_fsz) over PT_LOADs, re-walked here cheaply. */
    { const char* dd = getenv("SPU_DUMP_IMPORT");
      if (dd && *dd) {
          static uint32_t s_seen[16]; static int s_nseen = 0;
          int dup = 0;
          for (int k = 0; k < s_nseen; k++) if (s_seen[k] == src_ea) dup = 1;
          if (!dup && s_nseen < 16) {
              s_seen[s_nseen++] = src_ea;
              uint32_t ext = 0x40;
              for (uint16_t i2 = 0; i2 < phnum; i2++) {
                  uint32_t ph2 = phoff + (uint32_t)i2 * phentsz;
                  if (vm_read_be32(src_ea + ph2 + 0x00) != 1) continue;
                  uint32_t end2 = vm_read_be32(src_ea + ph2 + 0x04) + vm_read_be32(src_ea + ph2 + 0x10);
                  if (end2 > ext) ext = end2;
              }
              uint32_t shend = vm_read_be32(src_ea + 0x20) +
                               (uint32_t)vm_read_be16(src_ea + 0x2E) * vm_read_be16(src_ea + 0x30);
              if (shend > ext && shend < 0x400000) ext = shend;
              char path[512];
              snprintf(path, sizeof path, "%s/import_%08X.elf", dd, src_ea);
              FILE* fo = fopen(path, "wb");
              if (fo) { fwrite(vm_base + src_ea, 1, ext, fo); fclose(fo);
                        fprintf(stderr, "[SPU] import dumped: %s (%u bytes)\n", path, ext); }
          }
      } }
#ifdef _WIN32
    /* LBP retries this import in a tight loop (134x observed) with no other
     * syscall in between -- something it derives from the filled struct keeps
     * it unsatisfied. Print the guest caller chain for the first few so the
     * retry loop can be identified. */
    { static int _bt_n = 0;
      if (PS3_LOG_FIRST(_bt_n, 3)) {
          /* Matches func_entry in the generated ppu_recomp.h. */
          struct lv2_bt_fentry { uint64_t addr; void* func; const char* name; };
          extern const struct lv2_bt_fentry function_table[];
          extern const uint64_t function_table_count;
          void* bt[24]; unsigned short fr = RtlCaptureStackBackTrace(0, 24, bt, 0);
          char ln[800]; int p = snprintf(ln, sizeof ln, "[SPU]   import bt:");
          for (int i = 0; i < fr; i++) {
              uintptr_t t = (uintptr_t)bt[i]; uint32_t bg = 0; uintptr_t bh = 0;
              for (uint64_t k = 0; k < function_table_count; k++) {
                  uintptr_t h = (uintptr_t)function_table[k].func;
                  if (h <= t && h > bh) { bh = h; bg = (uint32_t)function_table[k].addr; }
              }
              if (bg && (t - bh) < 0x14000) p += snprintf(ln + p, sizeof(ln) - p, " %08X", bg);
          }
          fprintf(stderr, "%s\n", ln);
      } }
#endif
    fflush(stderr);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_image_open(*img, *path) — load an SPU ELF from the VFS, parse its
 * ELF32 header, and write the entry point + USER image type into the
 * sys_spu_image struct. The actual segment/code data isn't materialised
 * (we don't execute SPU); we only need entry to be correct so the SPU
 * PPU-fallback registry (ps3emu/spu_fallback.h) can match jobs by entry.
 *
 * sys_spu_image layout (16 bytes):
 *   +0  type    : u32  (0 = KERNEL, 1 = USER)
 *   +4  entry   : u32
 *   +8  segs    : u32 (EA of segment array, 0 if not materialised)
 *   +12 nsegs   : u32
 */
static int64_t sys_spu_image_open_handler(ppu_context* ctx)
{
    extern uint8_t* vm_base;
    uint32_t img_ea  = (uint32_t)ctx->gpr[3];
    uint32_t path_ea = (uint32_t)ctx->gpr[4];

    if (img_ea && vm_base) {
        memset(vm_base + img_ea, 0, 16);
        vm_write_be32(img_ea + 0, 1);        /* type = USER */
    }

    if (!path_ea || !vm_base) {
        fprintf(stderr, "[SPU] image_open img=0x%08X path=NULL — empty image\n", img_ea);
        fflush(stderr);
        ctx->gpr[3] = 0;
        return 0;
    }

    const char* ps3_path = (const char*)(vm_base + path_ea);
    char host_path[1024];
    sys_fs_translate_path(ps3_path, host_path, sizeof(host_path));

    FILE* f = fopen(host_path, "rb");
    if (!f) {
        fprintf(stderr, "[SPU] image_open img=0x%08X path='%s' (host: %s) — open failed\n",
                img_ea, ps3_path, host_path);
        fflush(stderr);
        /* Sony returns CELL_ENOENT for missing SPU images. Games often
         * pre-check, so a soft success keeps them moving. */
        ctx->gpr[3] = 0;
        return 0;
    }

    /* Read the WHOLE image into guest memory and hand it to the import path.
     *
     * This used to read 52 bytes, report e_entry and stop, on the reasoning that
     * lifted SPU code does not execute out of local store so the segments need
     * not be materialised. Two things actually do depend on them:
     *
     *   - the raw-SPU layer resolves an image to its lifted entry by
     *     FINGERPRINTING THE ELF BYTES, and only _sys_spu_image_import ever did
     *     that. A title loading raw SPU images by path never reached the
     *     registry, so a correctly registered image was never found and the SPU
     *     never started -- while the PPU span forever on SPU_Mbox_Stat waiting
     *     for a message from it.
     *   - lifted SPU code still READS local store for its own constants and
     *     data. An image whose descriptor carries zero segments comes up in
     *     4096 zeroed lines and halts at LS 0, which looks exactly like a
     *     lifting bug and is not one.
     *
     * An image named by path is an image imported from memory once the file has
     * been read in: same ELF, same segment table, same fingerprint. So stage the
     * bytes and call sys_spu_image_import_handler rather than re-deriving any of
     * it here -- re-deriving is how the two paths drifted apart to begin with.
     */
    long fsz = (fseek(f, 0, SEEK_END) == 0) ? ftell(f) : -1;
    if (fsz <= 0 || fsz > (long)SPU_IMAGE_STAGE_MAX || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        fprintf(stderr, "[SPU] image_open img=0x%08X path='%s' — implausible size %ld\n",
                img_ea, ps3_path, fsz);
        fflush(stderr);
        ctx->gpr[3] = 0;
        return 0;
    }

    /* Guest scratch for the staged ELF. It shares the 16 MB region below the TLS
     * block with the segment tables, which grow up from 0x0D000000; images grow
     * up from the halfway mark. Reaching the 8 MB that would let them meet needs
     * ~350k segment records, which no title comes close to. */
    static uint32_t s_spu_img_bump = SPU_IMAGE_STAGE_BASE;
    if (s_spu_img_bump + (uint32_t)fsz > SPU_IMAGE_STAGE_END)
        s_spu_img_bump = SPU_IMAGE_STAGE_BASE;                 /* wrap */
    uint32_t staged_ea = s_spu_img_bump;

    /* Read into a host buffer and copy, rather than fread-ing straight into the
     * guest map: a short read then cannot leave half an image staged for the
     * import path to parse as a whole one. */
    uint8_t* buf = (uint8_t*)malloc((size_t)fsz);
    size_t got = buf ? fread(buf, 1, (size_t)fsz, f) : 0;
    fclose(f);
    if (got != (size_t)fsz) {
        fprintf(stderr, "[SPU] image_open img=0x%08X path='%s' — short read "
                        "(%zu of %ld)\n", img_ea, ps3_path, got, fsz);
        fflush(stderr);
        free(buf);
        ctx->gpr[3] = 0;
        return 0;
    }
    memcpy(vm_base + staged_ea, buf, (size_t)fsz);
    free(buf);
    s_spu_img_bump += ((uint32_t)fsz + 0x7F) & ~0x7Fu;          /* keep it aligned */

    fprintf(stderr, "[SPU] image_open img=0x%08X path='%s' staged %ld bytes at "
                    "0x%08X\n", img_ea, ps3_path, fsz, staged_ea);
    fflush(stderr);

    /* Re-enter as an import of the staged bytes. gpr[4] is the source operand in
     * both calls -- a path here, a guest EA there -- so this is the same syscall
     * with the file resolved. */
    uint64_t saved_r4 = ctx->gpr[4], saved_r5 = ctx->gpr[5];
    ctx->gpr[4] = staged_ea;
    ctx->gpr[5] = 1;                                            /* DIRECT */
    int64_t rc = sys_spu_image_import_handler(ctx);
    ctx->gpr[4] = saved_r4;
    ctx->gpr[5] = saved_r5;

    /* sys_spu_image_open reports success/failure the same way, so let the
     * import result stand rather than overwriting it with a soft 0. */
    return rc;
}

/* ---------------------------------------------------------------------------
 * Process control
 *
 * sys_process_exit is how a guest ends its process when it is not linked
 * against the sysPrxForUser wrapper -- a bare-metal or PSL1GHT-style image
 * issues `sc` with r11 = 3 and nothing else. That number was never registered,
 * so it fell through to the catch-all stub in lv2_syscall(), which logs
 * "lv2_syscall 3 (stub)" and returns CELL_OK: the guest was told its own exit
 * succeeded and carried on executing past it. Route both process syscalls at
 * the same implementation the import path uses.
 * -----------------------------------------------------------------------*/
extern void sys_process_exit(int32_t exitcode);   /* libs/system/sysPrxForUser.c */
extern int32_t sys_process_getpid(void);

static int64_t sys_process_exit_handler(ppu_context* ctx)
{
    sys_process_exit((int32_t)ctx->gpr[3]);   /* does not return */
    return 0;
}

static int64_t sys_process_getpid_handler(ppu_context* ctx)
{
    ctx->gpr[3] = (uint64_t)(uint32_t)sys_process_getpid();
    return (int64_t)(int32_t)ctx->gpr[3];
}

/* sys_process_get_sdk_version (25)
 *
 * r3 = pid, r4 = guest address to store the version at.
 *
 * The number is 25, not the 23 an ordering of the sys_process family would
 * suggest, and this runtime had no name and no handler for it -- so a caller
 * got CELL_ENOSYS and a version it never wrote.
 *
 * libsre asks at startup, through _cellSpursGetSdkVersion, and an SDK version
 * is how it picks between feature sets. Failing the call does not stop it: it
 * trips the assert at usertrace.c:123, prints the SDK internal assertion
 * banner and carries on with no version at all, which is a worse place to be
 * than either answer, because everything version-gated after it is decided
 * against nothing.
 *
 * g_ps3_sdk_version is the value a port sets from its title's PROC_PARAM
 * segment, which is where the number really comes from -- the loader reads
 * sys_process_param_t.sdk_version out of the ELF. The pid in r3 is ignored:
 * there is one process here.
 */
static int64_t sys_process_get_sdk_version_handler(ppu_context* ctx)
{
    uint32_t version_ea = (uint32_t)ctx->gpr[4];
    if (!version_ea) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)CELL_EFAULT;
        return (int64_t)(int32_t)CELL_EFAULT;
    }
    const char* override = getenv("PS3_SDK_VERSION");
    uint32_t version = override && *override ? (uint32_t)strtoul(override, NULL, 0) : g_ps3_sdk_version;
    vm_write_be32(version_ea, version);
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_process_is_spu_lock_line_reservation_address (14)
 *
 * r3 = effective address, r4 = access-right flags (SPU_THR 0x2, RAW_SPU 0x1).
 * Asks lv2 whether SPUs may place lock-line reservations -- GETLLAR/PUTLLC --
 * on a range. SPURS calls it while validating its management areas during
 * cellSpursInitialize, and treats a failure as a reason to abort init, so the
 * unimplemented-syscall handler's CELL_ENOSYS takes a title down a path that
 * ends in a null management pointer rather than anywhere that names this.
 *
 * The number has been in lv2_syscall_table.h since it was written and nothing
 * ever registered a handler for it.
 *
 * Contract from RPCS3's sys_process.cpp
 * (process_is_spu_lock_line_reservation_address), classified by the guest
 * address segment: the flags must be non-zero and contain only the two SPU
 * bits, or EINVAL; the main-memory (0x0/0x1), user-64K (0x2), RSX-local
 * (0xC) and RawSPU-MMIO (0xE) segments are reservation-capable; private
 * SPU MMIO (0xF) refuses RawSPU with EPERM; the PPU stack segment (0xD) and
 * sys_vm mappings answer EPERM; holes in a mapped sys_vm region and
 * anything unmapped answer EINVAL. The old window checks stopped at the
 * 256 MB VM_MAIN window (0x00010000..0x1000FFFF) and answered EINVAL for
 * the rest of segment 0x1 -- mapped, reservation-capable memory -- which
 * SPURS's own validation then turned into a spurious
 * CELL_SPURS_CORE_ERROR_PERM.
 *
 * The classification lives in lv2_lock_line.c, where tests/syscalls can
 * reach it without linking this file's syscall layer. */
static int64_t sys_process_is_spu_lock_line_reservation_address(ppu_context* ctx)
{
    const int64_t rc = lv2_spu_lock_line_classify((uint32_t)ctx->gpr[3], ctx->gpr[4]);

    ctx->gpr[3] = (uint64_t)rc;
    return rc;
}

/* sys_spu_thread_write_snr (sc-184): write an SPU Signal Notification Register.
 * In OR mode (spu_cfg bit 0/1) the value is ORed into the pending register;
 * in overwrite mode (default) it replaces it. The SPU reads via RdSigNotify1/2
 * (read-and-clear; channel count = 1 while a value is pending). */
static int64_t sys_spu_thread_write_snr_handler(ppu_context* ctx)
{
    uint32_t tid = (uint32_t)ctx->gpr[3];
    uint32_t num = (uint32_t)ctx->gpr[4];
    uint32_t val = (uint32_t)ctx->gpr[5];
    if (num > 1) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002;
        return (int64_t)ctx->gpr[3];
    }
    spu_thread_t* t = spu_find_thread(tid);
    if (!t) {
        /* A SPU thread of a SPURS instance (ids from cellSpursGetInfo), which has no spu_thread_t of its own. */
        extern int cellSpurs_post_snr(uint32_t tid, uint32_t num, uint32_t val) __attribute__((weak));
        if (cellSpurs_post_snr && cellSpurs_post_snr(tid, num, val) == 0) {
            ctx->gpr[3] = 0;
            return 0;
        }
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010005;
        return (int64_t)ctx->gpr[3];
    }
    if (t->sctx) {
        spu_channel* ch = &t->sctx->ch_sig_notify[num];
        int or_mode = (t->spu_cfg >> num) & 1;
        if (or_mode && ch->count)
            ch->value |= val;
        else
            spu_channel_write(ch, val);
        extern void spu_ch_wake(spu_context*);
        spu_ch_wake(t->sctx);
        { static int n = 0; if (n < 12) { n++;
            fprintf(stderr, "[SPU] write_snr tid=0x%X snr%u <- 0x%08X (%s)\n",
                    tid, num + 1, val, or_mode ? "OR" : "overwrite");
            fflush(stderr); } }
    }
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_set_spu_cfg (sc-187): bits 0-1 = SNR1/SNR2 OR mode. */
static int64_t sys_spu_thread_set_spu_cfg_handler(ppu_context* ctx)
{
    uint32_t tid = (uint32_t)ctx->gpr[3];
    uint64_t val = (uint64_t)ctx->gpr[4];
    if (val & ~3ull) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010002;
        return (int64_t)ctx->gpr[3];
    }
    spu_thread_t* t = spu_find_thread(tid);
    if (!t) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010005;
        return (int64_t)ctx->gpr[3];
    }
    t->spu_cfg = (uint32_t)val;
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_get_spu_cfg (sc-188): read back the cfg word. */
static int64_t sys_spu_thread_get_spu_cfg_handler(ppu_context* ctx)
{
    uint32_t tid = (uint32_t)ctx->gpr[3];
    spu_thread_t* t = spu_find_thread(tid);
    if (!t) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010005;
        return (int64_t)ctx->gpr[3];
    }
    /* The ABI is (id, u64* value): the config is stored THROUGH the pointer in
     * r4. Setting r4 alone left the caller's u64 unwritten. r4 is still set, as
     * before. */
    { uint32_t out_ea = (uint32_t)ctx->gpr[4];
      if (out_ea) { vm_write_be32(out_ea, 0); vm_write_be32(out_ea + 4, (uint32_t)t->spu_cfg); } }
    ctx->gpr[4] = (uint64_t)t->spu_cfg;
    ctx->gpr[3] = 0;
    return 0;
}

/* Catch-all stub for SPU syscalls we don't model individually yet. */
/* sys_spu_thread_{set,get}_spu_cfg -- the SPU's signal-notification config
 * word. Both were stubs, which means set() dropped the value and get() handed
 * back whatever the stub returns; a title that writes a config and reads it
 * back to confirm sees a mismatch. Virtua Fighter 5 calls both, once each,
 * exactly as its "SPU Delegate" group starts.
 *
 * There is nothing to configure on our side -- the lifted SPU code does not
 * consult it -- so this is storage, per thread, which is all the ABI promises
 * the caller. */
extern void vm_write64(uint64_t a, uint64_t v);



static int64_t sys_spu_thread_stub(ppu_context* ctx)
{
    (void)ctx;
    ctx->gpr[3] = 0;
    return 0;
}

/* sys_spu_thread_bind_queue(id, spuq, spuq_num) / _unbind_queue(id, spuq_num):
 * the queue an SPU thread receives from with sys_spu_thread_receive_event
 * (stop 0x110, spuq_num written to its outbound mailbox). They used to be
 * stubs, so a lifted thread's receive had nothing to wait on: FMOD Ex's raw
 * SPU mixer (Heavenly Sword) spun on receive_event at boot while its PPU
 * side held FMOD's mutex, and the title's main thread blocked behind it.
 * spu_receive_event_wait() below looks the queue up here. */
#define SPU_BIND_MAX 64
static struct { uint32_t tid, num, queue; } s_spu_bind[SPU_BIND_MAX];
static int s_spu_bind_n;
uint32_t spu_thread_bound_queue(uint32_t tid, uint32_t num)
{
    for (int i = 0; i < s_spu_bind_n; i++)
        if (s_spu_bind[i].tid == tid && s_spu_bind[i].num == num) return s_spu_bind[i].queue;
    return 0;
}
/* g_spu_receive_event_hook (spu_channels.c): the lv2 half of
 * sys_spu_thread_receive_event for a lifted thread. Wait on the queue bound to
 * spuq_num and hand back {status, data1, data2, data3}. The wait goes in 20 ms
 * slices, not forever: lv2 stops a thread a group terminate finds blocked here,
 * and FMOD's mixer sits on this call whenever it is idle. Returns 1 with the
 * reply, 0 when nothing is bound (the caller leaves the stop as before), -1
 * when the thread was asked to stop. SPU_RECEIVE_EVENT=0 leaves the call
 * unserviced. */
static int spu_receive_event_wait(spu_context* sc, uint32_t num, uint32_t reply[4])
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = getenv("SPU_RECEIVE_EVENT"); s_on = !(e && e[0] == '0'); }
    if (!s_on) return 0;
    const uint32_t q = spu_thread_bound_queue(sc->spu_id, num);
    if (!q) return 0;
    ppu_context c;
    int64_t rc;
    for (;;) {
        memset(&c, 0, sizeof c);
        c.gpr[3] = q;        /* queue id */
        c.gpr[4] = 0;        /* no event structure: the reply is in r4-r7 */
        c.gpr[5] = 20000;    /* timeout, us */
        c.thread_id = 0x7F000000u | (sc->spu_id & 0xFFFFu);
        rc = sys_event_queue_receive(&c);
        if ((uint32_t)rc != (uint32_t)CELL_ETIMEDOUT) break;
        if (sc->stop_request) return -1;
    }
    /* The handler's return value is the status; c.gpr[3] still holds the
     * queue id. data1..data3 come back in r5..r7. */
    reply[0] = (uint32_t)rc;
    reply[1] = (uint32_t)c.gpr[5];
    reply[2] = (uint32_t)c.gpr[6];
    reply[3] = (uint32_t)c.gpr[7];
    return 1;
}
static int64_t sys_spu_thread_bind_queue_handler(ppu_context* ctx)
{
    const uint32_t tid = (uint32_t)ctx->gpr[3], q = (uint32_t)ctx->gpr[4], num = (uint32_t)ctx->gpr[5];
    int i = 0;
    for (; i < s_spu_bind_n; i++) if (s_spu_bind[i].tid == tid && s_spu_bind[i].num == num) break;
    if (i == s_spu_bind_n) {
        if (s_spu_bind_n >= SPU_BIND_MAX) { ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x80010004; return 0; } /* EAGAIN */
        s_spu_bind_n++;
    }
    s_spu_bind[i].tid = tid; s_spu_bind[i].num = num; s_spu_bind[i].queue = q;
    fprintf(stderr, "[SPU] bind_queue tid=0x%X queue=0x%X spuq_num=0x%X\n", tid, q, num);
    ctx->gpr[3] = 0;
    return 0;
}
static int64_t sys_spu_thread_unbind_queue_handler(ppu_context* ctx)
{
    const uint32_t tid = (uint32_t)ctx->gpr[3], num = (uint32_t)ctx->gpr[4];
    for (int i = 0; i < s_spu_bind_n; i++)
        if (s_spu_bind[i].tid == tid && s_spu_bind[i].num == num) { s_spu_bind[i] = s_spu_bind[--s_spu_bind_n]; break; }
    ctx->gpr[3] = 0;
    return 0;
}



/* sys_usbd_receive_event (540) -- a BLOCKING receive, not a poll.
 *
 * ps1_netemu starts a USB daemon thread (it gets that far now that _sys_malloc
 * works) whose whole body is: receive an event, dispatch it, repeat -- event 4
 * ends the thread, 3 is handled locally, 1 and 2 are forwarded with
 * sys_event_port_send. The unimplemented stub returned CELL_OK immediately with
 * the out-params untouched, so the guest read event type 0 and went straight
 * round again: 384,339 calls in a 45-second run, one thread burning a core flat
 * out and starving the SPUs that actually have work to do.
 *
 * On hardware and in RPCS3 this call SLEEPS until an event is queued. We have no
 * USB devices and no event source, so no event will ever arrive.
 * ponytail: sleep-and-return rather than a real wait queue -- it parks the thread
 * at ~50 Hz instead of blocking forever, so nothing can wedge on shutdown, and
 * the guest simply loops. Give it a real queue if a title ever needs USB events
 * (a pad through the USB stack rather than cellPad, say).
 */
static int64_t sys_usbd_receive_event_handler(ppu_context* ctx)
{
    uint32_t a1 = (uint32_t)ctx->gpr[4];
    uint32_t a2 = (uint32_t)ctx->gpr[5];
    uint32_t a3 = (uint32_t)ctx->gpr[6];
    /* Report "no event" explicitly; the stub left the guest reading its own
     * stack, which only happened to be zero. */
    if (a1) { vm_write_be32(a1, 0); vm_write_be32(a1 + 4, 0); }
    if (a2) { vm_write_be32(a2, 0); vm_write_be32(a2 + 4, 0); }
    if (a3) { vm_write_be32(a3, 0); vm_write_be32(a3 + 4, 0); }
#ifdef _WIN32
    Sleep(20);
#else
    { struct timespec ts = {0, 20*1000*1000}; nanosleep(&ts, 0); }
#endif
    return CELL_OK;
}

void lv2_register_all_syscalls(lv2_syscall_table* tbl)
{
    /* Initialize the table with unimplemented stubs first */
    lv2_syscall_table_init(tbl);

    /* Process control */
    lv2_syscall_register(tbl, SYS_PROCESS_GETPID, sys_process_getpid_handler);
    lv2_syscall_register(tbl, SYS_PROCESS_EXIT3,  sys_process_exit_handler);
    /* SYS_PROCESS_EXIT (22 on real lv2 / RPCS3) was never registered: a guest
     * issuing it fell through to the catch-all stub, which told the guest its
     * exit succeeded -- and the guest carried on executing. Registered as the
     * same handler as SYS_PROCESS_EXIT3 (3, the number bare-metal/newlib
     * images issue; both spell the same call). */
    lv2_syscall_register(tbl, SYS_PROCESS_EXIT,   sys_process_exit_handler);
    lv2_syscall_register(tbl, SYS_PROCESS_GET_SDK_VERSION, sys_process_get_sdk_version_handler);
    lv2_syscall_register(tbl, SYS_PROCESS_IS_SPU_LOCK_LINE_RESERVATION_ADDRESS,
                         sys_process_is_spu_lock_line_reservation_address);

    /* Thread management */
    sys_ppu_thread_init(tbl);

    /* Synchronization primitives */
    sys_mutex_init(tbl);
    sys_cond_init(tbl);
    sys_semaphore_init(tbl);
    sys_rwlock_init(tbl);

    /* Timer and time (registered before events so event handlers
     * override the conflicting syscall numbers 141, 142, 145) */
    sys_timer_init(tbl);

    /* Event queues, ports, and flags */
    sys_event_init(tbl);

    /* Memory management */
    sys_memory_init(tbl);
    sys_vm_init(tbl);

    /* Filesystem */
    sys_fs_init(tbl);

    /* RSX (libs/video/sys_rsx.c). Only a guest that talks to RSX through the
     * kernel needs these -- a title that imports cellGcmSys never issues one.
     * PS3 firmware modules link libgcm statically and go straight here. */
    sys_rsx_init(tbl);

    /* Raw SPUs (runtime/spu/spu_raw.c). Registered AFTER the SPU-thread block
     * below would be wrong -- 150..154 and 160/161 are raw-SPU numbers and the
     * generic SPU stubs must not claim them -- so keep this ahead of it and let
     * the loud stub handler cover anything neither owns. */
    sys_raw_spu_init(tbl);

    /* TTY (debug console I/O — used by CRT startup) */
    lv2_syscall_register(tbl, SYS_TTY_READ,  sys_tty_read);
    lv2_syscall_register(tbl, SYS_TTY_WRITE, sys_tty_write);
    /* Some SDK-era CRTs (Tokyo Jungle, Sonic/Gunstar hubs, 4 Elements HD) issue
     * sys_tty_write under the alternate number 988 (0x3DC) instead of 403; an
     * unimplemented return derails the CRT init table-walk into abort(). Alias it. */
    lv2_syscall_register(tbl, 988, sys_tty_write);

    /* sys_ss_get_open_psid (console PSN/NP identity) — LBP 1.30 reads it during
     * boot; the unimplemented stub left the out-param as garbage. */
    lv2_syscall_register(tbl, 872, sys_ss_get_open_psid_handler);

    /* sys_process_get_sdk_version (25). Reported as a stub for a long time and
     * returning CELL_OK with the out-param untouched, which reads as SDK 0.
     * That is not harmless: libgcm sizes the RSX local-memory heap off it with
     * a compatibility ladder (>=2.20 -> 249 MB, >=2.00 -> 242, >=1.90 -> 234,
     * >=1.80 -> 232, else 224), and ps1_netemu's cellGcmInit rejects a zero
     * outright -- which is what "[GPU] cellGcmInit failed" was: a process
     * syscall, not anything to do with RSX. Report a modern SDK, since the HLE
     * this runtime implements is the modern one. PS3_SDK_VERSION overrides. */
    lv2_syscall_register(tbl, 25, sys_process_get_sdk_version_handler);

    /* USB daemon event receive -- blocking on hardware; see the handler. */
    lv2_syscall_register(tbl, 540, sys_usbd_receive_event_handler);

    /* SPU syscalls — we don't execute SPU code but the PPU-side wrappers
     * need consistent IDs and out-params. See the stateful group tracker
     * above for contract notes. */
    lv2_syscall_register(tbl, 169,                            sys_spu_thread_stub); /* deprecated */
    lv2_syscall_register(tbl, SYS_SPU_INITIALIZE,             sys_spu_initialize_handler);
    lv2_syscall_register(tbl, SYS_SPU_IMAGE_OPEN,             sys_spu_image_open_handler);
    lv2_syscall_register(tbl, SYS_SPU_IMAGE_IMPORT,           sys_spu_image_import_handler);
    lv2_syscall_register(tbl, SYS_SPU_IMAGE_CLOSE,            sys_spu_thread_stub);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_CREATE,    sys_spu_thread_group_create_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_DESTROY,   sys_spu_thread_group_destroy_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_START,     sys_spu_thread_group_start_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_SUSPEND,   sys_spu_thread_stub);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_RESUME,    sys_spu_thread_stub);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_YIELD,     sys_spu_thread_stub);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_TERMINATE, sys_spu_thread_group_terminate_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_JOIN,      sys_spu_thread_group_join_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_INITIALIZE,      sys_spu_thread_initialize_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_SET_ARGUMENT,    sys_spu_thread_set_argument_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GET_EXIT_STATUS, sys_spu_thread_get_exit_status_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_CONNECT_EVENT,   sys_spu_thread_connect_event_handler);
    { extern void (*g_spu_out_mbox_hook)(uint32_t,uint32_t,int,uint32_t);
      g_spu_out_mbox_hook = ydkj_spu_out_mbox_deliver; }
    { extern int (*g_spu_user_event_hook)(spu_context*, uint32_t);
      g_spu_user_event_hook = spu_deliver_user_event; }
    { extern int (*g_spu_receive_event_hook)(spu_context*, uint32_t, uint32_t[4]);
      g_spu_receive_event_hook = spu_receive_event_wait; }
    lv2_syscall_register(tbl, SYS_SPU_THREAD_DISCONNECT_EVENT,sys_spu_thread_stub);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_CONNECT_EVENT, sys_spu_thread_group_connect_event_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_DISCONNECT_EVENT, sys_spu_thread_group_disconnect_event_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_WRITE_LS,        sys_spu_thread_write_ls_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_READ_LS,         sys_spu_thread_read_ls_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_WRITE_SNR,       sys_spu_thread_write_snr_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_SET_SPU_CFG,    sys_spu_thread_set_spu_cfg_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GET_SPU_CFG,    sys_spu_thread_get_spu_cfg_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_WRITE_SPU_MB,  sys_spu_thread_write_spu_mb_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_BIND_QUEUE,      sys_spu_thread_bind_queue_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_UNBIND_QUEUE,    sys_spu_thread_unbind_queue_handler);
    lv2_syscall_register(tbl, SYS_SPU_THREAD_GROUP_CONNECT_EVENT_ALL_THREADS, sys_spu_thread_group_connect_event_all_threads_handler);
}

/* ---------------------------------------------------------------------------
 * Boot-harness wiring
 *
 * The recompiled games call lv2_syscall() (defined in the PPU boot harness,
 * runtime/ppu/ppu_loader.cpp). That harness now consults this global table via
 * lv2_try_syscall(), so the CRT's semaphore / mutex / memory / fs syscalls hit
 * the real implementations registered above instead of a return-0 logger stub.
 * Call lv2_init_syscalls() once at startup.
 * -----------------------------------------------------------------------*/
lv2_syscall_table g_lv2_syscalls;

/* The one default handler lv2_syscall_table_init fills empty slots with (see
 * lv2_syscall_table.h). */
int64_t lv2_syscall_unimplemented(ppu_context* ctx)
{
    uint32_t num = (uint32_t)ctx->gpr[11];
    fprintf(stderr, "[LV2] unimplemented syscall %u (0x%X)\n", num, num);
    return (int64_t)(int32_t)CELL_ENOSYS;
}

/* Firmware imports that are ALSO lv2 syscalls.
 *
 * A title can reach these two ways: issue the raw `sc` (-> the syscall table
 * above) or call the sysPrxForUser userland wrapper by NID (-> ps3_hle_call).
 * LBP does the latter, and an unregistered NID falls to the unresolved-NID
 * stub, which returns CELL_OK WITHOUT touching the caller's out-params -- so
 * the caller reads its own uninitialised stack as the result. For
 * sys_spu_image_import that means a garbage sys_spu_image {segs, nsegs}, and
 * the caller (LBP func_00483498) then walks the bogus segment array until it
 * runs off the end of memory: on hardware that segfaults immediately, but our
 * demand-committed flat VM answers every stray read with a zero page, so it
 * silently swept ~3 GB of address space and hung the boot.
 *
 * Bridge them onto the NID path so both entries hit the same implementation.
 * The handlers already take the ppu_context and set gpr[3] themselves. */
extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));

#define LV2_HLE_BRIDGE(fn_name, handler)                                       static void fn_name(ppu_context* ctx) { (void)handler(ctx); }

LV2_HLE_BRIDGE(hle_sys_spu_image_import, sys_spu_image_import_handler)
LV2_HLE_BRIDGE(hle_sys_spu_image_open,   sys_spu_image_open_handler)

void lv2_init_syscalls(void)
{
    lv2_register_all_syscalls(&g_lv2_syscalls);

    ps3_hle_register_ctx(ps3_compute_nid("sys_spu_image_import"),
                         "sys_spu_image_import", hle_sys_spu_image_import);
    ps3_hle_register_ctx(ps3_compute_nid("sys_spu_image_open"),
                         "sys_spu_image_open",   hle_sys_spu_image_open);
}

/* Returns 1 (and sets gpr[3] from the handler) if `num` is a registered
 * syscall; 0 if unregistered (the caller keeps its own stub behaviour). The
 * sentinel is one real function (lv2_register.c), so the pointer comparison
 * is the same in every translation unit. */
int lv2_try_syscall(ppu_context* ctx)
{
    uint32_t num = (uint32_t)ctx->gpr[11];
    if (num >= LV2_SYSCALL_MAX)
        return 0;
    lv2_syscall_fn h = g_lv2_syscalls.handlers[num];
    if (!h || h == lv2_syscall_unimplemented)
        return 0;
    /* YDKJ diag: full event-syscall trace (#128..141) during SPURS init to find
     * why libsre asserts ESRCH in event_helper.c. Snapshot args BEFORE handler. */
    uint32_t _a3 = (uint32_t)ctx->gpr[3], _a4 = (uint32_t)ctx->gpr[4], _a5 = (uint32_t)ctx->gpr[5];
    ctx->gpr[3] = (uint64_t)h(ctx);
    /* LV2_ERRDBG=1: every syscall that returns non-OK, deduped by (number,
     * result). A guest that asserts on a result once per frame is easier to
     * find from this side than by reading its lifted code. */
    { static int _ed = -1; if (_ed < 0) _ed = getenv("LV2_ERRDBG") ? 1 : 0;
      if (_ed && (int32_t)ctx->gpr[3] != 0) {
          static uint64_t seen[64]; static int ns = 0;
          uint64_t k = ((uint64_t)num << 32) | (uint32_t)ctx->gpr[3];
          int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == k) f = 1;
          if (!f && ns < 64) { seen[ns++] = k;
              fprintf(stderr, "[lv2err] syscall %u(r3=0x%08X r4=0x%08X r5=0x%08X)"
                              " -> 0x%08X lr=0x%08X%c",
                      num, _a3, _a4, _a5, (uint32_t)ctx->gpr[3], (uint32_t)ctx->lr, 10); } } }
    return 1;
}
