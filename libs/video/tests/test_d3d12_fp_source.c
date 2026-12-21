#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
typedef uint32_t u32;
typedef uint8_t u8;
static u32 rsx_fp_program_size(const u8* p, u32 n)
{
    (void)p;
    return n;
}
#define RSX_FP_HLSL_BUFFER_SIZE (256u * 1024u)
static int calls;
static int rsx_fp_decompile_d3d12_units(const u8* p, u32 n, u32 c, u32 cube, int b1, char* text, u32 cap)
{
    assert(!b1);
    calls++;
    if (p[0] == 255)
        return -1;
    if (p[0] == 254) {
        assert(cap > 65536);
        memset(text, 'h', 65536);
        text[65536] = 0;
    } else
        snprintf(text, cap, "%d_%d_%u_%u_%u", p[0], p[n - 1], n, c, cube);
    return 7;
}
#include "../rsx_d3d12_fp_source.h"
int main(int argc, char** argv)
{
    assert(argc == 1 || argc == 2);
    if (argc == 1)
        fp_text_enabled = 1;
    static char out[RSX_FP_HLSL_BUFFER_SIZE];
    static u8 code[FP_TEXT_INPUT + 1];
    const u32 hash = 11;
#define CALL(n, c, m) fp_text_translate(code, n, hash, c, m, out, sizeof out)
    assert(CALL(128, 1, 2) == 7);
    out[0] = 'x';
    assert(CALL(128, 1, 2) == 7);
    if (argc == 2 && !strcmp(argv[1], "debug")) {
        assert(!fp_text_enabled && calls == 2);
        return 0;
    }
    assert(fp_text_enabled && calls == 1 && out[0] == '0');
    code[127] = 3;
    assert(CALL(128, 1, 2) == 7 && calls == 2);
    assert(CALL(128, 2, 2) == 7 && calls == 3);
    assert(CALL(128, 2, 3) == 7 && calls == 4);
    assert(CALL(129, 2, 3) == 7 && calls == 5);
    assert(CALL(129, 2, 3) == 7 && calls == 5);
    assert(CALL(sizeof code, 2, 3) == 7 && CALL(sizeof code, 2, 3) == 7 && calls == 7);
    code[0] = 254;
    assert(CALL(128, 2, 3) == 7 && CALL(128, 2, 3) == 7 && calls == 9);
    code[0] = 255;
    assert(CALL(128, 2, 3) < 0 && CALL(128, 2, 3) < 0 && calls == 11);
    for (unsigned i = 0; i < FP_TEXT_SLOTS; i++) {
        code[0] = (u8)(i + 1);
        assert(CALL(128, 2, 3) == 7);
    }
    code[0] = 0;
    assert(CALL(128, 2, 3) == 7 && calls == 12 + FP_TEXT_SLOTS);
    assert(CALL(128, 2, 3) == 7 && calls == 12 + FP_TEXT_SLOTS);
    /* Same bytes and low bits, but unit 15 changes the generated source.
     * Both variants must remain retrievable without decompilation. */
    const int before = calls;
    assert(CALL(128, 2, 0x8003u) == 7 && calls == before + 1);
    assert(!strcmp(out, "0_3_128_2_32771"));
    assert(CALL(128, 2, 3) == 7 && calls == before + 1);
    assert(!strcmp(out, "0_3_128_2_3"));
    assert(CALL(128, 2, 0x8003u) == 7 && calls == before + 1);
    assert(!strcmp(out, "0_3_128_2_32771"));
    printf("ok calls=%d slots=%u bytes=%zu\n", calls, FP_TEXT_SLOTS, sizeof fp_text_slots);
    return 0;
}
