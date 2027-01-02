/*
 * PS3_CLOCK_STEP_CAP's rule (runtime/syscalls/clock_step_cap.h), driven with
 * made-up host times: no title, no clock, no threads.
 *
 * clock_step_cap_lag: the guest clocks advance at most cap_ns from one flip
 * request to the next --
 *   - inside the cap nothing is held back;
 *   - past it the excess creeps at 2% of host time (98% held back), so the
 *     clocks keep strictly increasing for every thread;
 *   - 250 ms into the frame the holding stops growing (a load, not a slow
 *     frame);
 *   - and with the switch off (active 0, base 0) it is 0: host time.
 * clock_step_cap_apply: the clock is the same host reading less that lag --
 * the difference converted once, not each side separately -- so one reading
 * never yields a value below an earlier reading's.
 *
 * The second half compiles sys_timer.c in with the host clock replaced by a
 * fake one (the seam: clock_gettime(CLOCK_MONOTONIC) on POSIX,
 * QueryPerformanceCounter on Windows), and checks the property the pure
 * functions cannot see: on the cap-on path every host reading is taken with
 * s_cap_lk HELD. The fake clock try-acquires the lock on every reading; a
 * reading taken outside the lock records a failure. With the reading outside
 * the lock the fake also plays an adversarial interleaving -- it runs a flip
 * mark at a later time before returning the earlier one -- and the guest
 * clock is shown going backwards.
 */
#include "../runtime/syscalls/clock_step_cap.h"

#include <assert.h>
#include <stdio.h>

#define MS 1000000ull

static int g_fail;

#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint64_t ns_identity(uint64_t ns) { return ns; }
static uint64_t rule_tb_from_ns(uint64_t ns)
{
    return (ns / 1000000000ull) * 79800000ull + (ns % 1000000000ull) * 79800000ull / 1000000000ull;
}

/* The lag at 'now' in a frame that started at frame0, cap on. */
static uint64_t lag_at(uint64_t frame0, uint64_t cap, uint64_t now)
{
    return clock_step_cap_lag(0, frame0, cap, 1, now);
}

/* What the guest clocks advanced between two host times in one frame. */
static uint64_t guest_step(uint64_t frame0, uint64_t cap, uint64_t t0, uint64_t t1)
{
    return (t1 - t0) - (lag_at(frame0, cap, t1) - lag_at(frame0, cap, t0));
}

static void rule_test(void)
{
    const uint64_t cap = 58 * MS;
    const uint64_t frame0 = 1000 * MS;

    /* Off: no cap, no lag, host time as it always was. */
    for (uint64_t t = 0; t < 2000 * MS; t += 37 * MS)
        CHECK(clock_step_cap_lag(0, frame0, cap, 0, frame0 + t) == 0,
              "switch off must hold nothing back, at +%llu ms", (unsigned long long)(t / MS));
    CHECK(clock_step_cap_apply(frame0 + 5 * MS, 0, ns_identity) == frame0 + 5 * MS,
          "off: the clock is the host time");

    /* Off: the value is master's own formula, not a ns detour. On the POSIX
     * path master's timebase is exactly this split multiply of the host
     * monotonic ns; with no lag the apply must return it bit for bit. (The
     * Windows QPC route cannot be checked without a title.) */
    for (uint64_t ns = 0; ns < 3000000000000ull; ns += 123456789ull) {
        const uint64_t master = (ns / 1000000000ull) * 79800000ull +
                                (ns % 1000000000ull) * 79800000ull / 1000000000ull;
        CHECK(clock_step_cap_apply(ns, 0, rule_tb_from_ns) == master,
              "off: the timebase is master's formula at ns=%llu", (unsigned long long)ns);
    }

    /* Inside the cap: nothing held back, the guest gets the host's time. */
    CHECK(lag_at(frame0, cap, frame0) == 0, "a flip itself holds nothing back");
    CHECK(lag_at(frame0, cap, frame0 + cap) == 0, "at exactly the cap the lag is still 0");
    CHECK(guest_step(frame0, cap, frame0, frame0 + cap) == cap,
          "a frame of exactly the cap passes through unchanged");
    CHECK(guest_step(frame0, cap, frame0, frame0 + 20 * MS) == 20 * MS,
          "a fast frame is untouched");

    /* Past the cap: 2% creep. 50 ms over the cap is 1 ms of the guest clock. */
    CHECK(lag_at(frame0, cap, frame0 + cap + 50 * MS) == 49 * MS,
          "50 ms over the cap holds back 98%%, got %llu ms",
          (unsigned long long)(lag_at(frame0, cap, frame0 + cap + 50 * MS) / MS));
    CHECK(guest_step(frame0, cap, frame0, frame0 + cap + 50 * MS) == cap + 1 * MS,
          "a 108 ms frame advances the guest clock 59 ms");

    /* The cap is the point: a 200 ms frame does not advance the guest clock
     * 200 ms. Without the cap logic (lag always 0) this is the check that
     * fails. */
    const uint64_t slow = 200 * MS;
    const uint64_t step = guest_step(frame0, cap, frame0, frame0 + slow);
    CHECK(step < slow, "a 200 ms frame must not advance the guest clock 200 ms");
    CHECK(step <= cap + (slow - cap) * 2 / 100 + 1, "the step is the cap plus 2%% of the rest, got %llu us",
          (unsigned long long)(step / 1000));

    /* Strictly increasing, on the timebase's own unit, for every reading. */
    {   uint64_t prev_tb = 0;
        for (uint64_t t = 0; t <= 2000 * MS; t += 3 * MS) {
            const uint64_t tb = clock_step_cap_apply(frame0 + t, lag_at(frame0, cap, frame0 + t), rule_tb_from_ns);
            CHECK(tb > prev_tb, "the guest clock must rise at +%llu ms", (unsigned long long)(t / MS));
            prev_tb = tb;
        } }

    /* One ns at a time through the creep, on the timebase's own conversion:
     * the value never falls. Converting now and lag separately rounds each
     * down, so a step that crosses a timebase tick for now but not for lag
     * lost a tick; converting the difference once cannot. */
    {   uint64_t prev_tb = 0;
        for (uint64_t t = cap; t <= 400 * MS; t += 1) {
            const uint64_t tb = clock_step_cap_apply(frame0 + t, lag_at(frame0, cap, frame0 + t),
                                                    rule_tb_from_ns);
            CHECK(tb >= prev_tb, "the timebase value fell at +%llu ns: %llu < %llu",
                  (unsigned long long)t, (unsigned long long)tb, (unsigned long long)prev_tb);
            prev_tb = tb;
        } }

    /* 250 ms into the frame the holding stops growing: a 1 s load advances the
     * guest clock at the host rate after that point. */
    const uint64_t at250 = lag_at(frame0, cap, frame0 + 250 * MS);
    CHECK(at250 == (250 * MS - cap) * 98 / 100, "the lag at 250 ms, got %llu ms",
          (unsigned long long)(at250 / MS));
    CHECK(lag_at(frame0, cap, frame0 + 1 * 1000 * MS) == at250, "past 250 ms the lag is frozen");
    CHECK(guest_step(frame0, cap, frame0 + 250 * MS, frame0 + 1 * 1000 * MS) == 750 * MS,
          "after 250 ms the guest clock runs at the host rate");

    /* A cap of 250 ms or more leaves no creep window (the frame limit is the
     * cap), so such a frame is not held back at all. */
    CHECK(lag_at(frame0, 250 * MS, frame0 + 500 * MS) == 0,
          "a 250 ms cap holds nothing back");
    CHECK(lag_at(frame0, 400 * MS, frame0 + 500 * MS) == 0,
          "a 400 ms cap holds nothing back");

    /* At the next flip the lag is kept and the frame restarts: no jump. */
    {   const uint64_t t = frame0 + 200 * MS;
        const uint64_t kept = lag_at(frame0, cap, t);
        const uint64_t after = clock_step_cap_lag(kept, t, cap, 1, t);
        CHECK(after == kept, "a flip keeps the lag: no jump either way");
        CHECK(clock_step_cap_lag(kept, t, cap, 1, t + 10 * MS) == kept,
              "the next frame starts inside its cap"); }

    /* The seam: ONE host reading for the clock and the lag. An adversarial
     * interleaving, no threads: a frame past the cap, a flip mark landing
     * between two readings of the host clock (which raises the lag), and a
     * thread delayed to the later reading. The old shape -- clock from the
     * first reading, lag from the second -- returns a LOWER value than the
     * first read did; the one-reading shape below cannot, because the value
     * is a pure function of the reading it is given. */
    {   uint64_t base = 0, cap_ns = cap;
        const int active = 1;
        const uint64_t t1 = frame0 + 200 * MS;      /* 200 ms into the frame */
        const uint64_t t2 = t1 + 50 * MS;           /* read later: more lag */
        const uint64_t lag1 = clock_step_cap_lag(base, frame0, cap_ns, active, t1);
        const uint64_t lag2 = clock_step_cap_lag(base, frame0, cap_ns, active, t2);
        CHECK(lag2 > lag1, "the lag grows through the frame");
        /* Old shape as it was written: the clock from the read taken first,
         * the lag from the read taken second. */
        const uint64_t old_shape = t1 - lag2;
        const uint64_t first_read = t1 - lag1;
        CHECK(old_shape < first_read, "the two-reading shape goes backwards");
        /* One reading: the same t2 gives a value above the first read. */
        const uint64_t one_reading = clock_step_cap_apply(t2, lag2, ns_identity);
        CHECK(one_reading > first_read, "the one-reading shape rises");
        /* A flip mark between the readings moves the lag again: still no dip,
         * because the mark and the read each use one reading of their own. */
        const uint64_t lag3 = clock_step_cap_lag(lag2, t2, cap_ns, active, t2 + 1 * MS);
        CHECK(clock_step_cap_apply(t2 + 1 * MS, lag3, ns_identity) >= one_reading,
              "a flip between reads cannot lower a later value");
    }

    /* Over a whole 2 s frame, every reading yields a value at or above the
     * previous one, on the ns unit and on the timebase's. */
    {   uint64_t prev = 0, prev_tb = 0;
        for (uint64_t t = 0; t <= 2000 * MS; t += 1 * MS) {
            const uint64_t lag = lag_at(frame0, cap, frame0 + t);
            const uint64_t v = clock_step_cap_apply(frame0 + t, lag, ns_identity);
            const uint64_t tb = clock_step_cap_apply(frame0 + t, lag, rule_tb_from_ns);
            CHECK(v >= prev, "one reading, one value: never below the previous at +%llu ms",
                  (unsigned long long)(t / MS));
            CHECK(tb >= prev_tb, "the timebase unit too, at +%llu ms", (unsigned long long)(t / MS));
            prev = v; prev_tb = tb;
        } }
}

/* ---------------------------------------------------------------------------
 * The seam: sys_timer.c compiled in, the host clock faked.
 *
 * The cap's invariant is now - lag(now) never decreases per thread, and it
 * holds only if the host reading is taken with s_cap_lk held: a reading taken
 * outside the lock can be older than the flip mark that runs before the
 * reader takes it, and then the reader applies the newer lag to its older
 * reading. The fake host clock below try-acquires s_cap_lk on every reading:
 * a reading that gets the lock was taken outside it, and is a failure. It
 * also plays that interleaving -- a flip mark at a later time, run inside the
 * read -- but only for a read taken outside the lock, so on the fixed
 * structure it never runs (and could not: the lock is not recursive).
 * -----------------------------------------------------------------------*/
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#endif

/* Defined by sys_timer.c, included below; the fake clock calls it first. */
void ps3_clock_frame_mark(void);

static uint64_t g_fake_now;      /* the host clock the fixture's reads see */
static int      g_probe;         /* record the lock state of each reading */
static int      g_under_lock;   /* readings taken with s_cap_lk held */
static int      g_outside;      /* readings taken without it */
static int      g_inject;       /* 1 armed, 2 running: flip at g_inject_at */
static uint64_t g_inject_at;

/* Defined after the include, where s_cap_lk is visible: 1 if the lock is
 * held (a try-acquire fails), 0 if not (it succeeds, and is released). */
static int fixture_lock_held(void);

static void fixture_on_read(void)
{
    if (!g_probe) return;
    if (fixture_lock_held()) { g_under_lock++; return; }
    g_outside++;
    if (g_inject == 1) {
        /* The flip mark of a thread delayed inside its read: it runs at a
         * LATER host time than the reading about to be returned. */
        const uint64_t now = g_fake_now;
        g_inject = 2;
        g_fake_now = g_inject_at;
        ps3_clock_frame_mark();
        g_fake_now = now;
        g_inject = 0;
    }
}

#ifdef _WIN32
static BOOL fixture_qpc(LARGE_INTEGER* n)
{
    fixture_on_read();
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const uint64_t q = (uint64_t)f.QuadPart;
    n->QuadPart = (LONGLONG)((g_fake_now / 1000000000ull) * q +
                            (g_fake_now % 1000000000ull) * q / 1000000000ull);
    return TRUE;
}
#define QueryPerformanceCounter fixture_qpc
#else
static int fixture_clock_gettime(clockid_t id, struct timespec* ts)
{
    if (id != CLOCK_MONOTONIC) {   /* the wall clock stays real */
        struct timeval tv;
        gettimeofday(&tv, NULL);
        ts->tv_sec = tv.tv_sec; ts->tv_nsec = tv.tv_usec * 1000;
        return 0;
    }
    fixture_on_read();
    ts->tv_sec  = (time_t)(g_fake_now / 1000000000ull);
    ts->tv_nsec = (long)(g_fake_now % 1000000000ull);
    return 0;
}
#define clock_gettime fixture_clock_gettime
#endif

#include "../runtime/syscalls/sys_timer.c"

#ifdef _WIN32
#undef QueryPerformanceCounter
#else
#undef clock_gettime
#endif

/* What sys_timer.c calls besides the clock, stubbed. */
uint8_t* vm_base;
uint32_t ppu_vm_size;
void ppu_thread_note_block(uint64_t tid) { (void)tid; }
unsigned long long ps3_qpc_us(void) { return 0; }
void ppu_log_host_chain(const char* tag) { (void)tag; }
int sys_event_queue_push_periodic_by_id(uint32_t q, uint64_t s, uint64_t d1,
                                        uint64_t d2, uint64_t* ne, uint64_t p)
{
    (void)q; (void)s; (void)d1; (void)d2; (void)ne; (void)p;
    return 0;
}

static int fixture_lock_held(void)
{
#ifdef _WIN32
    if (TryAcquireSRWLockExclusive(&s_cap_lk)) {
        ReleaseSRWLockExclusive(&s_cap_lk);
        return 0;
    }
    return 1;
#else
    if (pthread_mutex_trylock(&s_cap_lk) == 0) {
        pthread_mutex_unlock(&s_cap_lk);
        return 0;
    }
    return 1;
#endif
}

static void cap_lock_test(void)
{
#ifdef _WIN32
    _putenv_s("PS3_CLOCK_STEP_CAP", "58");
#else
    setenv("PS3_CLOCK_STEP_CAP", "58", 1);
#endif
    const uint64_t F = 1000 * MS;
    g_fake_now = F;
    (void)ppu_timebase_now();       /* the first read: the cap's t0 */
    g_probe = 1;
    ps3_clock_frame_mark();        /* frame0 = F, base 0, active */

    /* Every cap-on reading is taken with the lock held: the timebase, system
     * time, the current time's monotonic reading, and the flip mark. On
     * Windows QPC serves both the monotonic clock and the wall clock, and
     * sys_time_get_current_time's wall reading is outside the lock by
     * necessity (it is not the cap's reading), so that call is probed on
     * POSIX only, where the two are distinct clocks. */
    g_fake_now = F + 200 * MS;
    (void)ppu_timebase_now();
    (void)ps3_system_time_us();
#ifndef _WIN32
    { ppu_context c; memset(&c, 0, sizeof c); (void)sys_time_get_current_time(&c); }
#endif
    ps3_clock_frame_mark();
    CHECK(g_outside == 0, "%d host reading(s) on the cap-on path were taken without s_cap_lk",
          g_outside);
    CHECK(g_under_lock >= 3, "the readings were seen under the lock (%d)", g_under_lock);

    /* The race, on the old structure. A thread reads the host clock at T1,
     * is delayed 5 ms, and a flip mark at T1+5 ms runs before it takes the
     * lock. The mark sets base = lag(T1+5 ms) and frame0 = T1+5 ms; the
     * delayed reader, now below frame0, gets lag = base and returns
     * T1 - lag(T1+5 ms), below its previous T1 - lag(T1). With the reading
     * under the lock the mark cannot run in between and the sequence is
     * monotonic. */
    const uint64_t T1 = g_fake_now + 200 * MS;
    g_fake_now = T1;
    const uint64_t v0 = ppu_timebase_now();
    g_inject_at = T1 + 5 * MS;
    g_inject = 1;
    const uint64_t v1 = ppu_timebase_now();
    CHECK(v1 >= v0, "a guest clock read went backwards: %llu -> %llu timebase ticks",
          (unsigned long long)v0, (unsigned long long)v1);
    /* And a read after the flip is not below either. */
    g_fake_now = g_inject_at;
    CHECK(ppu_timebase_now() >= v1, "the read after the flip is not below the previous one");

    /* The same property through the cap-on path, one ns at a time through the
     * creep on the timebase's unit: the guest clock never falls. */
    {   const uint64_t F2 = g_fake_now + 100 * MS;
        g_fake_now = F2;
        ps3_clock_frame_mark();
        uint64_t prev = 0;
        for (uint64_t t = 58 * MS; t < 59 * MS; t += 1) {
            g_fake_now = F2 + t;
            const uint64_t tb = ppu_timebase_now();
            CHECK(tb >= prev, "the cap-on timebase fell at +%llu ns: %llu < %llu",
                  (unsigned long long)t, (unsigned long long)tb, (unsigned long long)prev);
            prev = tb;
        } }
}

int main(void)
{
    rule_test();
    cap_lock_test();
#ifdef _WIN32
    /* The same module keeps Windows from throttling a title in the background. */
    static lv2_syscall_table tbl;
    sys_timer_init(&tbl);
    PROCESS_POWER_THROTTLING_STATE th = { PROCESS_POWER_THROTTLING_CURRENT_VERSION, 0, 0 };
    CHECK(GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &th, sizeof th) &&
          (th.ControlMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) && !th.StateMask,
          "power throttling is opted out of (control %lu, state %lu)", th.ControlMask, th.StateMask);
#endif
    if (g_fail) { fprintf(stderr, "%d FAILED\n", g_fail); return 1; }
    puts("PASS: the step cap bounds a frame's guest step, creeps at 2%, stops at 250 ms, is host time when off, derives clock and lag from one reading, and takes that reading under its lock");
    return 0;
}
