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
 * clock_step_cap_apply: the clock is the same host reading less that lag, so
 * one reading never yields a value below an earlier reading's.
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
static uint64_t tb_from_ns(uint64_t ns)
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

int main(void)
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
        CHECK(clock_step_cap_apply(ns, 0, tb_from_ns) == master,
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
            const uint64_t tb = clock_step_cap_apply(frame0 + t, lag_at(frame0, cap, frame0 + t), tb_from_ns);
            CHECK(tb > prev_tb, "the guest clock must rise at +%llu ms", (unsigned long long)(t / MS));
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
            const uint64_t tb = clock_step_cap_apply(frame0 + t, lag, tb_from_ns);
            CHECK(v >= prev, "one reading, one value: never below the previous at +%llu ms",
                  (unsigned long long)(t / MS));
            CHECK(tb >= prev_tb, "the timebase unit too, at +%llu ms", (unsigned long long)(t / MS));
            prev = v; prev_tb = tb;
        } }

    if (g_fail) { fprintf(stderr, "%d FAILED\n", g_fail); return 1; }
    puts("PASS: the step cap bounds a frame's guest step, creeps at 2%, stops at 250 ms, is host time when off, and derives clock and lag from one reading");
    return 0;
}
