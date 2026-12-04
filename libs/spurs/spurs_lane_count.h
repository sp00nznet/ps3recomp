/* Optional worker count for SPURS instances with more than one lane. */
#ifndef PS3RECOMP_SPURS_LANE_COUNT_H
#define PS3RECOMP_SPURS_LANE_COUNT_H

#include <stdint.h>

#define SPURS_LANES_MAX 6u

/* Return the selected count, or the requested count for an invalid setting. */
static inline uint32_t spurs_lane_count(uint32_t requested, const char* setting)
{
    if (!setting || !*setting) return requested;
    uint32_t n = 0;
    for (const char* p = setting; *p; ++p) {
        /* Bound the prefix before multiplication to prevent overflow. */
        if (*p < '0' || *p > '9' || n > SPURS_LANES_MAX) return requested;
        n = n * 10u + (uint32_t)(*p - '0');
    }
    return n >= 1u && n <= SPURS_LANES_MAX ? n : requested;
}

#endif
