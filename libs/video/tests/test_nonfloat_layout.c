/* cc -std=c17 -O2 -Iinclude -Ilibs/video libs/video/rsx_vertex_fetch.c \
 *    libs/video/tests/test_nonfloat_layout.c -o /tmp/nonfloat && /tmp/nonfloat */
#include "rsx_vertex_fetch.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static u8 guest[4096];
u8* vm_base = guest;
static unsigned calls;
u32 cellGcmResolveLocated(int local, u32 off)
{
    ++calls;
    if (local) return 128 + off;
    return off < 512 ? 1024 + off : 2048 + off;
}

int main(void)
{
    static rsx_state st;
    rsx_array_layout layout[16];
    rsx_vertex_attrib* a = &st.vertex_attribs[0];
    for (u32 i = 0; i < sizeof guest; ++i) guest[i] = (u8)(i * 37u + i / 8);
    a->enabled = 1;
    a->stride = 16;
    for (u32 main_mem = 0; main_mem < 2; ++main_mem) {
        a->offset = (main_mem << 31) | 480;
        for (u32 type = 1; type <= 7; ++type) {
            a->type = type;
            for (u32 n = 1; n <= 4; ++n) {
                a->size = n;
                rsx_prepare_nonfloat(&st, layout);
                assert(!!layout[0].stride == (type != 2));
                if (!layout[0].stride) continue;
                for (u32 vi = 0; vi < 8; ++vi) {
                    float ref[4], got[4];
                    rsx_fetch_attrib(&st, 0, vi, ref);
                    calls = 0;
                    rsx_fetch_nonfloat(&layout[0], vi, got);
                    assert(calls == main_mem && !memcmp(got, ref, sizeof got));
                }
            }
        }
    }
    a->type = 7;
    a->offset = 0;
    rsx_prepare_nonfloat(&st, layout);
    guest[128] = 99;
    float current[4];
    rsx_fetch_nonfloat(&layout[0], 0, current);
    assert(current[0] == 99);
    /* Preserve the original u32 offset arithmetic and rebuild on change. */
    a->offset = 16;
    rsx_prepare_nonfloat(&st, layout);
    rsx_fetch_nonfloat(&layout[0], 0x0fffffffu, current);
    assert(current[0] == 99);
    rsx_fetch_nonfloat(&layout[0], 0, current);
    assert(current[0] == guest[144]);
    a->frequency = 2;
    rsx_prepare_nonfloat(&st, layout);
    assert(!layout[0].stride);
    a->frequency = 1;
    st.frequency_divider_op = 1;
    rsx_prepare_nonfloat(&st, layout);
    assert(!layout[0].stride);
    st.frequency_divider_op = 0;
    rsx_prepare_nonfloat(&st, layout);
    assert(layout[0].stride);
    a->stride = 0;
    rsx_prepare_nonfloat(&st, layout);
    assert(!layout[0].stride);
    puts("PASS non-float vertex layouts, guest translation and fallback");
    return 0;
}
