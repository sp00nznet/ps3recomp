#pragma once
#if !defined(_WIN64) || !defined(__clang__) || !defined(__x86_64__)
#error "Ordered SPURS workers require x64 Windows and clang-cl"
#endif
#include "spurs_profile_table.h"
/* Only programs with audited channels and declared access layouts may run ahead. */
typedef struct {
    uint32_t d, pc, code, chain, owner, spu, idx;
    uint64_t tag, *target;
    spurs_profile *profile;
    spurs_transfer_plan plan;
    unsigned ds;
    spurs_profile *prior[4];
    unsigned char desc[1024], bytes[SPURS_PLAN_BYTES];
    volatile long turn, done;
    int checked, invalid, finished, early;
} spurs_candidate;
extern __declspec(thread) spurs_candidate *spurs_ahead;
extern __declspec(thread) const spurs_transfer_plan *spurs_plan_leader;
extern __declspec(thread) spurs_profile *spurs_leader_profile;

extern spurs_profile_table spurs_profiles;

#ifdef PS3RECOMP_SPURS_RECORD_LAYOUT
#define SPURS_ALLOW_RECORDS 1
#else
#define SPURS_ALLOW_RECORDS 0
#endif
