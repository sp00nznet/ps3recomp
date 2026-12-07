/* Authored lane-setting cases. No guest program or game data. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../libs/spurs/spurs_lane_count.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    static const struct {
        const char* setting;
        uint32_t requested, expected;
    } cases[] = {
        {NULL, 5, 5}, {"", 5, 5}, {"6", 5, 6}, {"4", 5, 4},
        {"1", 5, 1}, {"06", 5, 6}, {"6", 2, 6}, {"0", 5, 5},
        {"7", 5, 5}, {"12", 5, 5}, {"x", 5, 5}, {"5x", 5, 5},
        {"-1", 5, 5}, {"+6", 5, 5}, {"6 ", 5, 5},
        {"4294967297", 5, 5}, {"99999999999999999999", 5, 5},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        assert(spurs_lane_count(cases[i].requested, cases[i].setting) == cases[i].expected);
    puts("PASS: SPURS lane-setting parser");
    return 0;
}
