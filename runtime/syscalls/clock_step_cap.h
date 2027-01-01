/*
 * ps3recomp - PS3_CLOCK_STEP_CAP: the guest clocks' advance inside one frame.
 *
 * PS3_CLOCK_STEP_CAP=<ms>[,<from s>] (opt-in, default off) is a cap on how far
 * the guest-visible clocks -- the PPU timebase (mftb/mftbu, and mfspr TBL/TBU
 * where the lifter emits it), sys_time_get_system_time and
 * sys_time_get_current_time -- advance from one flip request to the next:
 *
 *   - inside the cap the clocks are the host's, unchanged;
 *   - past it they creep at 2% of host time, so they stay strictly
 *     increasing for every thread that reads them;
 *   - 250 ms into the frame the holding stops growing and they run at the
 *     host rate again (a frame past 250 ms is a load or a hitch, not a slow
 *     frame);
 *   - at the next flip the lag is kept, not repaid, and the frame restarts:
 *     no jump either way.
 *
 * So a title that takes its step from its clock sees no step above <ms> from
 * a frame shorter than 250 ms: under 1000/<ms> frames a second it runs in slow
 * motion instead of taking larger steps. Sleeps, timeouts, the vblank and the
 * audio stay on host time. <from s> counts from the first guest clock read.
 *
 * The two functions below are the whole rule, plain functions of their
 * inputs, so that they can be tested without a running title
 * (tests/test_clock_step_cap.c); sys_timer.c only keeps the state, the lock
 * and the switch. Both take the caller's ONE host reading 'now' -- taken
 * under that lock: the clock value and the lag it subtracts must come from
 * the same reading, and the reading must be ordered against the flip marks,
 * or a thread delayed between them could see the clock go backwards.
 */
#ifndef PS3RECOMP_CLOCK_STEP_CAP_H
#define PS3RECOMP_CLOCK_STEP_CAP_H

#include <stdint.h>

/* How much the guest clocks are held back at host time 'now', in ns.
 *
 *   base      the lag kept from the previous flips
 *   frame0    host time of the last flip request
 *   cap_ns    the cap: the most the clocks may advance in one frame
 *   active    0 until the frame clock has been armed
 *
 * 0 when the cap is off (active 0, base 0). */
static inline uint64_t clock_step_cap_lag(uint64_t base, uint64_t frame0, uint64_t cap_ns,
                                          int active, uint64_t now)
{
    uint64_t lag = base;
    if (active && now > frame0 + cap_ns) {
        const uint64_t limit = cap_ns < 250000000ull ? 250000000ull - cap_ns : 0;
        uint64_t over = now - frame0 - cap_ns;
        if (over > limit) over = limit;
        lag += over * 98ull / 100ull;
    }
    return lag;
}

/* The guest clock at host time 'now': the host time less 'lag', converted to
 * the guest's unit by 'from_ns' (e.g. the timebase at 79.8 MHz). The
 * difference is converted once -- not each side separately, whose two
 * roundings can make the guest value fall by a unit even as now - lag rises --
 * so the value is monotonic whenever now - lag is. With no lag it is exactly
 * from_ns(now). */
static inline uint64_t clock_step_cap_apply(uint64_t now, uint64_t lag,
                                            uint64_t (*from_ns)(uint64_t))
{
    if (!lag) return from_ns(now);
    return from_ns(now > lag ? now - lag : 0);
}

#endif /* PS3RECOMP_CLOCK_STEP_CAP_H */
