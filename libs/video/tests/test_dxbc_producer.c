#include "../rsx_d3d12_shader_cache.h"
#include <assert.h>

int main(void)
{
    rsx_dxbc_header want, stored, disk;
    assert(LoadLibraryA("d3dcompiler_47.dll"));
    assert(rsx_dxbc_identity(&want, 16, "main", "ps_5_0", 0, 0));
    stored = want;
    stored.compiler_stamp = 0x11112222;
    stored.compiler_size = 0x33334444;
    rsx_dxbc_pack_config(NULL);
    assert(!rsx_dxbc_pack_match(&stored, &want, &disk, 0));
    rsx_dxbc_pack_config("11112222:33334444-");
    assert(!rsx_dxbc_pack_match(&stored, &want, &disk, 0));
    rsx_dxbc_pack_config("11112222:33334444");
    assert(!rsx_dxbc_pack_match(&stored, &want, &disk, 1));
    assert(rsx_dxbc_pack_match(&stored, &want, &disk, 0));
    assert(rsx_dxbc_same(&stored, &disk));
    stored.flags1 ^= 1;
    assert(!rsx_dxbc_pack_match(&stored, &want, &disk, 0));
    assert(rsx_dxbc_pack_match(&want, &want, &disk, 1));
    return 0;
}
