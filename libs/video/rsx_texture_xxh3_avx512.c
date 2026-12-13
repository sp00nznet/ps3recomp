/* Optional x64 specialization. Keep AVX-512 out of the caller so the
 * same binary runs on machines without OS support for the ZMM state. */
#ifdef PS3RECOMP_XXH3_AVX512
#define XXH_INLINE_ALL
#include <xxhash.h>
#if XXH_VECTOR != XXH_AVX512
#error "The wide texture hash must be built with AVX-512F"
#endif

__declspec(noinline) unsigned long long rsx_texture_hash_avx512(const void* src, size_t n)
{
    return XXH3_64bits(src, n);
}
#endif
