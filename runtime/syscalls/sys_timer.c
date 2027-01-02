/*
 * ps3recomp - Timer and time syscalls (implementation)
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE /* tm_gmtoff on glibc */
#endif
#include "sys_timer.h"
#include "clock_step_cap.h"   /* PS3_CLOCK_STEP_CAP's arithmetic */
#include "sys_ppu_thread.h"   /* ppu_thread_note_block */
#include <time.h>
#include "sys_event.h"
#include "../memory/vm.h"
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include <stdlib.h>
#include "ps3emu/log_first.h"
#include "ps3emu/ps3_env_once.h"   /* PS3_CLOCK_STEP_CAP, looked up once */
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
#ifndef _WIN32
#include <sched.h>    /* sched_yield: the opt-in short-usleep yield */
#endif
#include "ps3emu/thread_name.h"

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_timer_info g_sys_timers[SYS_TIMER_MAX];

#ifdef _WIN32
static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_init = 0;

static void ensure_qpc_init(void)
{
    if (!s_qpc_init) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_init = 1;
    }
}

int64_t lv2_usec_deadline(uint64_t usec)
{
    LARGE_INTEGER now;
    ensure_qpc_init();
    QueryPerformanceCounter(&now);
    return now.QuadPart +
        (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
}

int lv2_deadline_passed(int64_t deadline)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart >= deadline;
}
#endif

/* ---------------------------------------------------------------------------
 * PS3_CLOCK_STEP_CAP=<ms>[,<from s>] -- the guest clocks' advance per frame.
 *
 * Opt-in, default off. The guest-visible clocks (the timebase below,
 * sys_time_get_system_time, sys_time_get_current_time) advance at most <ms>
 * from one flip request to the next; past that they creep at 2% of host time
 * and 250 ms into the frame they run at the host rate again. clock_step_cap.h
 * has the rule; this is the state, the switch and the lock.
 *
 * Every guest clock goes through clock_cap_read when the cap is on, which
 * takes ONE host reading UNDER THE LOCK and derives both the clock and the
 * lag from it: a thread delayed between a reading and the lock, or a flip
 * mark landing between them, could otherwise return an old clock minus a
 * newer lag and go backwards. The lock orders every reading against every
 * flip mark, so inside clock_cap_locked frame0 <= now always holds. (The one
 * exception is sys_time_get_current_time: the guest gets the wall clock, and
 * the lag is measured on the monotonic clock -- two readings by necessity,
 * documented where it happens; the monotonic one is still taken under the
 * lock.)
 *
 * With the variable unset each clock runs master's own code: one branch on
 * s_cap_on (a file-scope flag, set by the first read through ps3_env_once)
 * and then exactly the expression it had before -- the QPC-to-timebase and
 * QPC-to-us split multiplies, not a route through ns. No lock, no second
 * reading, no getenv.
 * -----------------------------------------------------------------------*/
static int      s_cap_on;      /* PS3_CLOCK_STEP_CAP is set and valid */
static int      s_cap_init;
static int      s_cap_active;
static uint64_t s_cap_ns, s_cap_from_ns, s_cap_t0, s_cap_base, s_cap_frame0;
#ifdef _WIN32
static SRWLOCK s_cap_lk = SRWLOCK_INIT;
#else
static pthread_mutex_t s_cap_lk = PTHREAD_MUTEX_INITIALIZER;
#endif

static uint64_t clock_host_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER n; ensure_qpc_init(); QueryPerformanceCounter(&n);
    const uint64_t q = (uint64_t)s_qpc_freq.QuadPart, v = (uint64_t)n.QuadPart;
    return (v / q) * 1000000000ull + (v % q) * 1000000000ull / q;
#else
    return host_monotonic_ns();
#endif
}

/* The cap's state is read or changed at host time 'now' (one reading, the
 * caller's, taken with s_cap_lk held). mark != 0: a flip request, so the
 * frame restarts here. */
static uint64_t clock_cap_locked(uint64_t now, int mark)
{
    uint64_t lag;
    if (!s_cap_t0) s_cap_t0 = now;
    lag = clock_step_cap_lag(s_cap_base, s_cap_frame0, s_cap_ns, s_cap_active, now);
    if (mark) {
        if (!s_cap_active && now - s_cap_t0 >= s_cap_from_ns) {
            s_cap_active = 1;
            fprintf(stderr, "[clock] PS3_CLOCK_STEP_CAP: active from %.1f s\n", (double)(now - s_cap_t0) / 1e9);
        }
        s_cap_base = lag; s_cap_frame0 = now;
    }
    return lag;
}

/* The switch, read once through ps3_env_once (no getenv from then on). */
static void clock_cap_init(void)
{
    const char* e = ps3_env_once("PS3_CLOCK_STEP_CAP");
    if (e && *e) {
        char* p = NULL;
        long ms = strtol(e, &p, 10);
        double from = (p && *p == ',') ? atof(p + 1) : 0.0;
        if (ms >= 5 && ms <= 1000 && from >= 0.0) {
            s_cap_ns = (uint64_t)ms * 1000000ull; s_cap_from_ns = (uint64_t)(from * 1e9);
            fprintf(stderr, "[clock] PS3_CLOCK_STEP_CAP: guest clocks advance at most %ld ms a guest frame, "
                            "from %.1f s after the first guest clock read\n", ms, from);
            s_cap_on = 1;
        } else fprintf(stderr, "[clock] PS3_CLOCK_STEP_CAP wants <ms 5-1000>[,<from s>]\n");
    }
    s_cap_init = 1;
}

/* Is the cap on? One predictable branch on the file-scope flag once the
 * switch has been read; the init check is a second one, in the first reads
 * only (clock_cap_init runs once). */
static int clock_cap_enabled(void)
{
    if (!s_cap_init) clock_cap_init();
    return s_cap_on;
}

/* One guest clock read, cap on: the host reading is taken WITH THE LOCK
 * HELD, so it is ordered against every flip mark, and the clock and the lag
 * both come from it. A reading taken outside the lock could be older than
 * the flip mark that then sets the lag: the thread would return an old clock
 * minus a newer lag, i.e. go backwards. Inside the lock frame0 <= now always
 * holds, and lag's slope is at most 0.98, so now - lag(now) never decreases.
 *
 * Also returns the lag through lag_out when it is not NULL (system time and
 * current time need the lag itself, not the clock). */
static uint64_t clock_cap_read(uint64_t* lag_out)
{
    if (!s_cap_init) clock_cap_init();
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_cap_lk);
#else
    pthread_mutex_lock(&s_cap_lk);
#endif
    const uint64_t now = clock_host_ns();
    const uint64_t lag = clock_cap_locked(now, 0);
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s_cap_lk);
#else
    pthread_mutex_unlock(&s_cap_lk);
#endif
    if (lag_out) *lag_out = lag;
    return now;
}

/* The guest asked for a flip: a frame boundary for PS3_CLOCK_STEP_CAP. The
 * host reading is taken under the lock, as every cap-on reading is. */
void ps3_clock_frame_mark(void)
{
    if (!s_cap_init) clock_cap_init();
    if (!s_cap_on) return;
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_cap_lk);
#else
    pthread_mutex_lock(&s_cap_lk);
#endif
    (void)clock_cap_locked(clock_host_ns(), 1);
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s_cap_lk);
#else
    pthread_mutex_unlock(&s_cap_lk);
#endif
}

/* The ns -> guest unit conversions, for clock_step_cap_apply. */
static uint64_t tb_from_ns(uint64_t ns)
{
    return (ns / 1000000000ull) * PS3_TIMEBASE_FREQ +
           (ns % 1000000000ull) * PS3_TIMEBASE_FREQ / 1000000000ull;
}

static uint64_t us_from_ns(uint64_t ns) { return ns / 1000ull; }

/* ---------------------------------------------------------------------------
 * PPU timebase (mftb/mftbu) -- THE guest clock.
 *
 * One global monotonic counter scaled to the PS3 timebase (79.8 MHz),
 * counted from host boot. The old lifter emission was a per-call-site
 * static that advanced 16667 ticks PER READ -- not a clock at all: every
 * guest timing loop (media pacers, throttles, profilers) computed garbage
 * from it, and each call site had a PRIVATE counter that only moved when
 * polled. Overflow-safe split multiply (rem < qpf, so
 * rem * 79.8e6 < ~8e14 << 2^63).
 * -----------------------------------------------------------------------*/
uint64_t ppu_timebase_now(void)
{
    if (!clock_cap_enabled()) {
        /* Master's code, unchanged, when the cap is off. */
#ifdef _WIN32
        ensure_qpc_init();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        uint64_t d = (uint64_t)now.QuadPart;
        uint64_t q = (uint64_t)s_qpc_freq.QuadPart;
        return (d / q) * PS3_TIMEBASE_FREQ + (d % q) * PS3_TIMEBASE_FREQ / q;
#else
        const uint64_t ns = host_monotonic_ns();
        return (ns / 1000000000ull) * PS3_TIMEBASE_FREQ +
               (ns % 1000000000ull) * PS3_TIMEBASE_FREQ / 1000000000ull;
#endif
    }
    /* Cap on: ONE host reading, taken under the lock, feeds both the clock
     * and the lag (clock_cap_read above): two readings could return an old
     * clock minus a newer lag. */
    uint64_t lag;
    const uint64_t now = clock_cap_read(&lag);
    return clock_step_cap_apply(now, lag, tb_from_ns);
}

/* Microseconds of guest system time (sys_time_get_system_time). On Windows
 * it counts from the first read, elsewhere it is the host monotonic clock.
 * cellGcmGetLastFlipTime stamps flips with it too: titles pace frames as
 * period - (system time - last flip time), so the two must share clock and
 * unit (the flip stamp used to be absolute QPC nanoseconds, which made that
 * difference meaningless and every such limiter sleep its whole period). */
uint64_t ps3_system_time_us(void)
{
    if (!clock_cap_enabled()) {
        /* Master's code, unchanged, when the cap is off. */
#ifdef _WIN32
        ensure_qpc_init();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        uint64_t d = (uint64_t)now.QuadPart;
        uint64_t q = (uint64_t)s_qpc_freq.QuadPart;
        return (d / q) * 1000000ull + (d % q) * 1000000ull / q;
#else
        return host_monotonic_ns() / 1000ull;
#endif
    }
    /* Cap on: one host reading, under the lock, for the stamp and the lag. */
    uint64_t lag;
    const uint64_t now = clock_cap_read(&lag);
    return clock_step_cap_apply(now, lag, us_from_ns);
}

#ifndef _WIN32
uint64_t host_monotonic_ns(void)
{
#ifdef __APPLE__
    /* numer and denom in one 64-bit word, so a thread reading the clock for
     * the first time never sees one half from another thread's store. */
    static uint64_t cached_ratio;
    uint64_t ratio = __atomic_load_n(&cached_ratio, __ATOMIC_RELAXED);
    if (!ratio) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        ratio = ((uint64_t)tb.numer << 32) | tb.denom;
        __atomic_store_n(&cached_ratio, ratio, __ATOMIC_RELAXED);
    }
    const uint64_t t = mach_absolute_time();
    /* Apple silicon's timebase is always 125/3 (24 MHz). With constants the
     * compiler does the division without a hardware divide. */
    if (ratio == ((UINT64_C(125) << 32) | 3) && t <= UINT64_MAX / 125)
        return t * 125 / 3;
    /* Split so t * numer cannot overflow. */
    const uint32_t numer = (uint32_t)(ratio >> 32), denom = (uint32_t)ratio;
    return (t / denom) * numer + (t % denom) * numer / denom;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
#endif

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

static void write_be64(uint32_t addr, uint64_t val)
{
    uint64_t* p = (uint64_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 56) & 0xFFULL) |
          ((val >> 40) & 0xFF00ULL) |
          ((val >> 24) & 0xFF0000ULL) |
          ((val >>  8) & 0xFF000000ULL) |
          ((val <<  8) & 0xFF00000000ULL) |
          ((val << 24) & 0xFF0000000000ULL) |
          ((val << 40) & 0xFF000000000000ULL) |
          ((val << 56) & 0xFF00000000000000ULL);
#endif
    *p = val;
}

/* ---------------------------------------------------------------------------
 * sys_timer_usleep
 *
 * r3 = microseconds
 * -----------------------------------------------------------------------*/
int64_t sys_timer_usleep(ppu_context* ctx)
{
    uint64_t usec = LV2_ARG_U64(ctx, 0);
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */
    { extern unsigned long long ps3_qpc_us(void);
      static int n=0; if (PS3_LOG_FIRST(n, 60))
        fprintf(stderr, "[WAIT] t=%lluus timer_usleep(%llu us) lr=0x%08llX cia=0x%08llX\n", ps3_qpc_us(),
        (unsigned long long)usec, (unsigned long long)ctx->lr, (unsigned long long)ctx->cia); }
    /* PS3_POLLTOP=<seconds>: name the usleep poll sites.
     *
     * A title that is "hung" is usually not blocked on anything -- every thread
     * is spinning on sys_timer_usleep waiting for a flag, and [BLOCKSUM] only
     * says "syscall 141, 12s". This histograms the callers over a window and
     * prints the top ones, so the answer is a guest address rather than a
     * count. Keyed on ctx->lr: a host-stack backtrace through lifted code has
     * no unwind tables and invents chains (see the Guitar Hero III writeup),
     * and lr is the only guest chain that survives.
     *
     * Deliberately unlocked: the counts are a diagnostic, and a lost increment
     * under a race cannot change which site is at the top of a 30k-per-second
     * poll. */
    { static long s_pt = -1;
      if (s_pt < 0) { const char* e = getenv("PS3_POLLTOP");
                      s_pt = e ? (long)strtoul(e, 0, 10) : 0;
                      if (s_pt < 0) s_pt = 0; }
      if (s_pt > 0) {
        enum { PT_MAX = 128 };
        static uint32_t pt_lr[PT_MAX]; static uint32_t pt_n[PT_MAX];
        static uint64_t pt_us[PT_MAX]; static int pt_used = 0;
        static uint32_t pt_tid[PT_MAX];
        static unsigned long long pt_win = 0;
        uint32_t lr = (uint32_t)ctx->lr;
        int i = 0;
        for (; i < pt_used; i++) if (pt_lr[i] == lr) break;
        if (i == pt_used && pt_used < PT_MAX) {
            pt_lr[pt_used] = lr;
            /* The thread matters as much as the site: "who is waiting" is the
             * half that says whether a poll is the engine idling or the main
             * thread stuck. */
            pt_tid[pt_used] = (uint32_t)ctx->thread_id;
            pt_used++;
        }
        if (i < PT_MAX) { pt_n[i]++; pt_us[i] += usec; }
        { extern unsigned long long ps3_qpc_us(void);
          unsigned long long now = ps3_qpc_us();
          if (!pt_win) pt_win = now;
          else if (now - pt_win >= (unsigned long long)s_pt * 1000000ull) {
            fprintf(stderr, "--- usleep poll sites (last %lds) ---\n", s_pt);
            for (int k = 0; k < 8; k++) {
              int best = -1;
              for (int j = 0; j < pt_used; j++)
                if (pt_n[j] && (best < 0 || pt_n[j] > pt_n[best])) best = j;
              if (best < 0) break;
              fprintf(stderr, "  %8u calls  %6llums slept  tid=%-3u lr=0x%08X\n",
                      pt_n[best], (unsigned long long)(pt_us[best] / 1000),
                      pt_tid[best], pt_lr[best]);
              pt_n[best] = 0;
            }
            fflush(stderr);
            for (int j = 0; j < pt_used; j++) { pt_n[j] = 0; pt_us[j] = 0; }
            pt_win = now;
          } } } }

    /* PS3_WAIT_OBJ=<lr-hex>: when a usleep spin is reached from this return
     * address, dump the registers and the object they point at. A poll loop
     * tells you WHERE it is spinning; this tells you WHAT it is spinning on,
     * which is the part you actually need to find who never releases it. */
    { static long s_wo = -1;
      if (s_wo < 0) { const char* e = getenv("PS3_WAIT_OBJ");
                      s_wo = e ? (long)strtoul(e, 0, 16) : 0; }
      if (s_wo && (uint32_t)ctx->lr == (uint32_t)s_wo) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8)) {
          /* Dump the words at EVERY plausible object register, not just r29.
           * Which register holds the object is per-title -- r29 was right for
           * the title this was written for and is a spin COUNTER in Guitar
           * Hero III, where the object is in r30/r31. Printing one guess makes
           * the tool silently report the wrong memory as "the thing it waits
           * on", which is worse than printing nothing. */
          fprintf(stderr, "[wait-obj] lr=0x%08X sleep=%lluus", (uint32_t)ctx->lr,
                  (unsigned long long)usec);
          static const int regs[] = { 28, 29, 30, 31, 3 };
          for (unsigned ri = 0; ri < sizeof regs / sizeof regs[0]; ri++) {
            const int r = regs[ri];
            const uint32_t o = (uint32_t)ctx->gpr[r];
            fprintf(stderr, "  r%d=0x%08X", r, o);
            /* Only deref something that looks like a guest pointer: a small
             * integer is a count, and dumping "memory at 4" is noise. */
            if (vm_base && o >= 0x10000u) {
              fprintf(stderr, "[");
              for (int w = 0; w < 4; w++) {
                const uint8_t* q = vm_base + o + (unsigned)w * 4u;
                uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                             ((uint32_t)q[2] << 8)  | (uint32_t)q[3];
                fprintf(stderr, "%s%08X", w ? " " : "", v);
              }
              fprintf(stderr, "]");
            }
          }
          fprintf(stderr, "\n"); fflush(stderr);
        } } }

    /* POLLSITE: resolve the host chain of the 1ms poller (LBP bringup) to
     * guest functions -- names the stage that is starving. */
    { static int _ps = -1; if (_ps < 0) _ps = getenv("POLLSITE") ? 12 : 0;
      if (_ps > 0 && usec == 1000) { _ps--;
        extern void ppu_log_host_chain(const char*);
        ppu_log_host_chain("usleep1ms"); } }

#ifdef _WIN32
    /* Use high-resolution sleep via waitable timer for better precision */
    if (usec >= 1000) {
        HANDLE timer = CreateWaitableTimerW(NULL, TRUE, NULL);
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -((LONGLONG)usec * 10); /* 100ns units, negative = relative */
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(timer, INFINITE);
            CloseHandle(timer);
        } else {
            Sleep((DWORD)(usec / 1000));
        }
    } else if (usec > 0) {
        /* Sub-millisecond sleep. Sleep()/waitable timers round up to the
         * ~0.5-1 ms scheduler quantum, far too coarse for a guest that relies
         * on accurate microsecond pacing -- a short usleep() spin waiting on
         * another thread to make progress otherwise collapses to a single yield
         * and busy-spins at full speed (so the wait is effectively a no-op).
         * Busy-wait to a precise QPC deadline, yielding inside the spin
         * (SwitchToThread) so a sibling host thread the guest may be waiting on
         * still gets the core. Mirrors RPCS3's "Usleep Only" TSC busy-tail.
         *
         * PS3_USLEEP_WAIT_US=<n> (default 0, off): a sub-millisecond sleep of
         * at least n us waits on a high-resolution waitable timer instead. The
         * spin keeps a logical processor busy for the whole sleep, and a
         * thread that polls with ~800 us sleeps (GoW:A's EdgeWatchdog) holds
         * one all the time; such a poller only needs to wake roughly on time. */
        static int s_wait_us = -1;
        if (s_wait_us < 0) { const char* e = getenv("PS3_USLEEP_WAIT_US"); s_wait_us = e ? atoi(e) : 0; }
        if (s_wait_us > 0 && usec >= (uint64_t)s_wait_us) {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
            static __declspec(thread) HANDLE t_timer;
            if (!t_timer)
                t_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                 TIMER_ALL_ACCESS);
            if (t_timer) {
                LARGE_INTEGER due;
                due.QuadPart = -((LONGLONG)usec * 10);
                if (SetWaitableTimer(t_timer, &due, 0, NULL, NULL, FALSE)) {
                    WaitForSingleObject(t_timer, INFINITE);
                    return CELL_OK;
                }
            }
        }
        ensure_qpc_init();
        LARGE_INTEGER qpc_start, qpc_now;
        QueryPerformanceCounter(&qpc_start);
        const int64_t qpc_deadline = qpc_start.QuadPart +
            (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
        do {
            SwitchToThread();
            QueryPerformanceCounter(&qpc_now);
        } while (qpc_now.QuadPart < qpc_deadline);
    }
#else
    /* PS3RECOMP_USLEEP_SPIN_US=<n> (opt-in; unset or 0 = off): a usleep
     * shorter than n microseconds yields to a CLOCK_MONOTONIC deadline instead
     * of calling nanosleep, as the Windows branch above does for every
     * sub-millisecond wait. Guests commonly poll a flag with usleep(1..10); a
     * nanosleep that short returns only after the kernel's timer slack (50 us
     * by default on Linux) plus a wakeup, so each poll sees the flag tens of
     * microseconds late. Yielding keeps the core available to the sibling
     * thread the guest is waiting on. Longer sleeps still nanosleep. */
    static long s_spin_us = -1;
    long spin_us = __atomic_load_n(&s_spin_us, __ATOMIC_RELAXED);
    if (spin_us < 0) {
        const char* e = getenv("PS3RECOMP_USLEEP_SPIN_US");
        const long v = e ? strtol(e, NULL, 10) : 0;
        spin_us = v > 0 ? v : 0;
        if (__atomic_exchange_n(&s_spin_us, spin_us, __ATOMIC_RELAXED) < 0 && spin_us)
            fprintf(stderr, "[sys_timer] usleep below %ld us yields to its deadline\n", spin_us);
    }
    if (usec > 0 && usec < (uint64_t)spin_us) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const uint64_t deadline = (uint64_t)now.tv_sec * 1000000000ull +
                                  (uint64_t)now.tv_nsec + usec * 1000ull;
        do {
            sched_yield();
            clock_gettime(CLOCK_MONOTONIC, &now);
        } while ((uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec < deadline);
    } else if (usec > 0) {
        struct timespec ts;
        ts.tv_sec  = (time_t)(usec / 1000000);
        ts.tv_nsec = (long)((usec % 1000000) * 1000);
        nanosleep(&ts, NULL);
    }
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_sleep
 *
 * r3 = seconds
 * -----------------------------------------------------------------------*/
int64_t sys_timer_sleep(ppu_context* ctx)
{
    uint32_t sec = LV2_ARG_U32(ctx, 0);
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */

#ifdef _WIN32
    Sleep(sec * 1000);
#else
    sleep(sec);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_current_time
 *
 * r3 = pointer to receive seconds (u64*)
 * r4 = pointer to receive nanoseconds (u64*)
 * -----------------------------------------------------------------------*/
/* LV2 144: r3/r4 point to signed BE32 minute offsets. The first is the
 * standard UTC offset; the second is the current seasonal adjustment.
 * Derive the adjustment instead of assuming every DST shift is 60 minutes. */
int64_t sys_time_get_timezone(ppu_context* ctx)
{
    uint32_t zone_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t dst_addr = LV2_ARG_PTR(ctx, 1);
    if (!zone_addr || !dst_addr || zone_addr > UINT32_MAX - 3 || dst_addr > UINT32_MAX - 3)
        return (int32_t)CELL_EFAULT;

    int32_t standard_minutes, daylight_minutes;
#ifdef _WIN32
    /* Ask the system, not the C runtime: _get_timezone and _get_dstbias do not exist in the msvcrt.dll that a
     * MinGW-w64 toolchain with the msvcrt runtime links against. Bias is minutes west of UTC. */
    TIME_ZONE_INFORMATION tz;
    DWORD zone_id = GetTimeZoneInformation(&tz);
    if (zone_id == TIME_ZONE_ID_INVALID)
        return (int32_t)CELL_EAGAIN;
    standard_minutes = -(int32_t)(tz.Bias + tz.StandardBias);
    daylight_minutes = zone_id == TIME_ZONE_ID_DAYLIGHT ? -(int32_t)(tz.DaylightBias - tz.StandardBias) : 0;
#else
    time_t now = time(NULL);
    struct tm local;
    if (!localtime_r(&now, &local)) return (int32_t)CELL_EAGAIN;
    daylight_minutes = 0;
    if (local.tm_isdst > 0) {
        struct tm standard = local;
        standard.tm_isdst = 0;
        time_t standard_epoch = mktime(&standard);
        if (standard_epoch == (time_t)-1) return (int32_t)CELL_EAGAIN;
        daylight_minutes = (int32_t)(difftime(standard_epoch, now) / 60);
    }
    standard_minutes = (int32_t)(local.tm_gmtoff / 60) - daylight_minutes;
#endif
    write_be32(zone_addr, (uint32_t)standard_minutes);
    write_be32(dst_addr, (uint32_t)daylight_minutes);
    return CELL_OK;
}

int64_t sys_time_get_current_time(ppu_context* ctx)
{
    uint32_t sec_addr  = LV2_ARG_PTR(ctx, 0);
    uint32_t nsec_addr = LV2_ARG_PTR(ctx, 1);

    uint64_t sec, nsec;

#ifdef _WIN32
    ensure_qpc_init();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    /* Convert QPC to seconds + nanoseconds */
    sec  = (uint64_t)(now.QuadPart / s_qpc_freq.QuadPart);
    uint64_t remainder = (uint64_t)(now.QuadPart % s_qpc_freq.QuadPart);
    nsec = (remainder * 1000000000ULL) / (uint64_t)s_qpc_freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    sec  = (uint64_t)ts.tv_sec;
    nsec = (uint64_t)ts.tv_nsec;
#endif

    /* PS3_CLOCK_STEP_CAP. This is the one guest clock with two readings by
     * necessity: the wall clock above (CLOCK_REALTIME, or QPC on Windows) is
     * what the guest gets, and the cap's lag is measured on the monotonic
     * clock. The lag comes from ONE monotonic reading, taken under the cap's
     * lock here, and is subtracted from the wall-clock value read in this same
     * call. With the cap off nothing extra is read and the value is master's. */
    if (clock_cap_enabled()) {
        uint64_t lag;
        (void)clock_cap_read(&lag);
        if (lag) {
            uint64_t total = sec * 1000000000ULL + nsec;
            total = total > lag ? total - lag : 0;
            sec = total / 1000000000ULL; nsec = total % 1000000000ULL;
        }
    }

    if (sec_addr != 0) {
        write_be64(sec_addr, sec);
    }
    if (nsec_addr != 0) {
        write_be64(nsec_addr, nsec);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_timebase_frequency
 *
 * Returns the PS3 timebase frequency in r3.
 * -----------------------------------------------------------------------*/
int64_t sys_time_get_timebase_frequency(ppu_context* ctx)
{
    (void)ctx;
    return (int64_t)PS3_TIMEBASE_FREQ;
}

/* ---------------------------------------------------------------------------
 * Periodic timer thread
 * -----------------------------------------------------------------------*/

/* Forward declaration */
static void timer_send_event(sys_timer_info* t);

/* Microseconds on a monotonic host clock: the timer's expiration times. */
static uint64_t timer_now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return (uint64_t)(n.QuadPart / f.QuadPart) * 1000000ull +
           (uint64_t)(n.QuadPart % f.QuadPart) * 1000000ull / (uint64_t)f.QuadPart;
#else
    return host_monotonic_ns() / 1000ull;
#endif
}

#ifdef _WIN32
static DWORD WINAPI timer_thread_proc(LPVOID param)
{
    sys_timer_info* t = (sys_timer_info*)param;
    ps3_thread_name("lv2 timer");

    while (t->running) {
        DWORD ms = (DWORD)(t->period_usec / 1000);
        if (ms == 0) ms = 1;

        DWORD result = WaitForSingleObject(t->stop_event, ms);
        if (result == WAIT_OBJECT_0) {
            break; /* stop signaled */
        }

        if (t->running) {
            timer_send_event(t);
        }
    }

    return 0;
}
#else
static void* timer_thread_proc(void* param)
{
    sys_timer_info* t = (sys_timer_info*)param;

    pthread_mutex_lock(&t->mtx);
    while (!t->stop_flag) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(t->period_usec / 1000000);
        ts.tv_nsec += (long)((t->period_usec % 1000000) * 1000);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }

        int rc = pthread_cond_timedwait(&t->cv, &t->mtx, &ts);
        if (t->stop_flag) break;

        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&t->mtx);
            timer_send_event(t);
            pthread_mutex_lock(&t->mtx);
        }
    }
    pthread_mutex_unlock(&t->mtx);

    return NULL;
}
#endif

static void timer_send_event(sys_timer_info* t)
{
    if (t->event_queue_id <= 0 || t->event_queue_id > SYS_EVENT_QUEUE_MAX)
        return;

    /* lv2 (and RPCS3) deliver the connect's data1/data2 and, in data3, the
     * EXPIRATION TIME -- which advances every period. It was 0 here, so a
     * consumer that paces itself by the delta between ticks saw no time pass:
     * Twisted Metal's BoomRangBuss audio driver wakes on this timer, derives
     * how many blocks to service from data3, and serviced none, ever -- so
     * brb_StartSession timed out and every later BRB request hung.
     *
     * The queue is pinned for the send (and a full queue drops the event):
     * a destroy racing this callback must not reuse the queue's native lock. */
    (void)sys_event_queue_push_periodic_by_id((uint32_t)t->event_queue_id, t->source,
                                               t->data1, t->data2, &t->next_expire,
                                               t->period_usec);
}
#ifdef PS3_SYNC_TEST_HOOKS
void sys_timer_test_send_event(sys_timer_info* t)
{
    timer_send_event(t);
}
#endif

/* ---------------------------------------------------------------------------
 * sys_timer_create
 *
 * r3 = pointer to receive timer ID (u32*)
 * -----------------------------------------------------------------------*/
int64_t sys_timer_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);

    int slot = -1;
    for (int i = 0; i < SYS_TIMER_MAX; i++) {
        if (!g_sys_timers[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_EAGAIN;

    sys_timer_info* t = &g_sys_timers[slot];
    memset(t, 0, sizeof(*t));
    t->active  = 1;
    t->running = 0;
    t->event_queue_id = 0;

#ifdef _WIN32
    t->stop_event    = NULL;
    t->thread_handle = NULL;
    t->timer_handle  = NULL;
#else
    pthread_mutex_init(&t->mtx, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->stop_flag = 0;
#endif

    uint32_t timer_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, timer_id);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_destroy
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_destroy(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    /* Stop if running */
    if (t->running) {
        t->running = 0;
#ifdef _WIN32
        if (t->stop_event) SetEvent(t->stop_event);
        if (t->thread_handle) {
            WaitForSingleObject(t->thread_handle, 3000);
            CloseHandle(t->thread_handle);
        }
        if (t->stop_event) CloseHandle(t->stop_event);
#else
        pthread_mutex_lock(&t->mtx);
        t->stop_flag = 1;
        pthread_cond_signal(&t->cv);
        pthread_mutex_unlock(&t->mtx);
        pthread_join(t->thread, NULL);
        pthread_mutex_destroy(&t->mtx);
        pthread_cond_destroy(&t->cv);
#endif
    }

    t->active = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_connect_event_queue
 *
 * r3 = timer_id
 * r4 = queue_id
 * r5 = source
 * r6 = data1
 * -----------------------------------------------------------------------*/
int64_t sys_timer_connect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);
    uint32_t queue_id = LV2_ARG_U32(ctx, 1);
    uint64_t source   = LV2_ARG_U64(ctx, 2);
    uint64_t data1    = LV2_ARG_U64(ctx, 3);
    uint64_t data2    = LV2_ARG_U64(ctx, 4);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = (int32_t)queue_id;
    t->source         = source;
    t->data1          = data1;
    t->data2          = data2;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_disconnect_event_queue
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_disconnect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_start
 *
 * r3 = timer_id
 * r4 = base_time (absolute start time, 0 = now)
 * r5 = period_usec
 * -----------------------------------------------------------------------*/
int64_t sys_timer_start(ppu_context* ctx)
{
    uint32_t timer_id    = LV2_ARG_U32(ctx, 0);
    /* uint64_t base_time = LV2_ARG_U64(ctx, 1); -- ignored for now */
    uint64_t period      = LV2_ARG_U64(ctx, 2);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (t->running)
        return (int64_t)(int32_t)CELL_EBUSY;

    if (period == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    t->period_usec = period;
    t->running     = 1;
    t->next_expire = timer_now_us() + period;

#ifdef _WIN32
    t->stop_event    = CreateEventA(NULL, TRUE, FALSE, NULL);
    t->thread_handle = CreateThread(NULL, 0, timer_thread_proc, t, 0, NULL);
#else
    t->stop_flag = 0;
    pthread_create(&t->thread, NULL, timer_thread_proc, t);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_stop
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_stop(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (!t->running)
        return CELL_OK;

    t->running = 0;

#ifdef _WIN32
    if (t->stop_event) SetEvent(t->stop_event);
    if (t->thread_handle) {
        WaitForSingleObject(t->thread_handle, 3000);
        CloseHandle(t->thread_handle);
        t->thread_handle = NULL;
    }
    if (t->stop_event) {
        CloseHandle(t->stop_event);
        t->stop_event = NULL;
    }
#else
    pthread_mutex_lock(&t->mtx);
    t->stop_flag = 1;
    pthread_cond_signal(&t->cv);
    pthread_mutex_unlock(&t->mtx);
    pthread_join(t->thread, NULL);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 *
 * NOTE: There are syscall number collisions in the existing table:
 *   SYS_TIMER_USLEEP (141) == SYS_EVENT_FLAG_WAIT (141)
 *   SYS_TIMER_SLEEP  (142) == SYS_EVENT_FLAG_TRYWAIT (142)
 *   SYS_TIME_GET_CURRENT_TIME (145) == SYS_EVENT_FLAG_CANCEL (145)
 * The event flag handlers are registered separately and will win.
 * Timer sleep/time functions should be called via wrapper functions
 * or fixed syscall numbers should be assigned.
 * For now, we register the timer-specific syscalls that don't collide.
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4   /* SDK 10.0.22000 */
#endif
/* Windows 11 slows a program down while another window is in front: EcoQoS, and
 * waits of up to 15.6 ms whatever timeBeginPeriod asked for. Twisted Metal's
 * movies then showed 12 pictures a second instead of 24 and lost a tenth of
 * their sound. Windows 10 refuses the second flag. */
static void host_keep_speed_in_background(void)
{
    PROCESS_POWER_THROTTLING_STATE st = { PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0 };
    if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st)) return;
    st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
}
#endif

void sys_timer_init(lv2_syscall_table* tbl)
{
    memset(g_sys_timers, 0, sizeof(g_sys_timers));

#ifdef _WIN32
    ensure_qpc_init();
    host_keep_speed_in_background();
#endif

    lv2_syscall_register(tbl, SYS_TIMER_CREATE,                   sys_timer_create);
    lv2_syscall_register(tbl, SYS_TIMER_DESTROY,                  sys_timer_destroy);
    lv2_syscall_register(tbl, SYS_TIMER_START,                    sys_timer_start);
    lv2_syscall_register(tbl, SYS_TIMER_STOP,                     sys_timer_stop);
    lv2_syscall_register(tbl, SYS_TIMER_CONNECT_EVENT_QUEUE,      sys_timer_connect_event_queue);
    lv2_syscall_register(tbl, SYS_TIMER_DISCONNECT_EVENT_QUEUE,   sys_timer_disconnect_event_queue);

    /* These have conflicting numbers with event flag syscalls.
     * Register them here -- last registration wins. If events are
     * registered after timers, the event handlers will override.
     * The runtime should dispatch timer_usleep/sleep/get_current_time
     * via direct function calls instead. */
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEBASE_FREQUENCY, sys_time_get_timebase_frequency);
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEZONE, sys_time_get_timezone);

    /* Register these but be aware of collisions */
    lv2_syscall_register(tbl, SYS_TIMER_USLEEP,            sys_timer_usleep);
    lv2_syscall_register(tbl, SYS_TIMER_SLEEP,             sys_timer_sleep);
    lv2_syscall_register(tbl, SYS_TIME_GET_CURRENT_TIME,   sys_time_get_current_time);
}
