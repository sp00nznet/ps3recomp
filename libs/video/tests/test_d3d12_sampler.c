#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <assert.h>
#include <string.h>
typedef uint32_t u32;
typedef uint8_t u8;
#include "rsx_d3d12_sampler.h"

/* Feed the production lookup, including its key masks, with a small stand-in
 * for the descriptor heap. Direct descriptor conversion misses key collisions. */
typedef struct {
    u32 fp_addr;
    struct { u32 addr, filter, ctrl0, border; int set; u32 raw; } tex[16];
} D3D12DrawRecord;
static struct { u32 samp_n, samp_key[2048][4]; } s_d3d;
static D3D12_SAMPLER_DESC heap[2048];
static void vp_sampler_write(u32 i, const D3D12_SAMPLER_DESC* d) { heap[i] = *d; }
#include "sampler_lookup.inc"

static int check_lookup(void)
{
    D3D12DrawRecord draw = {0};
    assert(!_putenv_s("RSX_WRAP_U_FP", "abcd,1234"));
    vp_sampler_defaults();
    assert(vp_sampler(&draw, 0) == 0 && vp_sampler(&draw, 2) == 1);
    assert(heap[0].MaxLOD == D3D12_FLOAT32_MAX && heap[1].MaxLOD == D3D12_FLOAT32_MAX);
    draw.tex[0].set = 1;
    draw.tex[0].filter = 0x02062000u;
    draw.tex[0].ctrl0 = 0x80000000u;
    int mask = vp_sampler(&draw, 0);
    draw.tex[0].ctrl0 |= 2304u << 7;
    int atlas = vp_sampler(&draw, 0);
    if (mask == atlas || heap[mask].MaxLOD != 0 || heap[atlas].MaxLOD != 9) return 1;
    draw.tex[0].ctrl0 |= 385u << 19;
    int partial = vp_sampler(&draw, 0);
    assert(partial != atlas && heap[partial].MinLOD == 385.0f / 256.0f);
    draw.tex[0].ctrl0 ^= 0x8000000Fu;
    assert(vp_sampler(&draw, 0) == partial);
    draw.tex[0].ctrl0 = 0x80000000u;
    assert(vp_sampler(&draw, 0) == mask && s_d3d.samp_n == 5);
    draw.fp_addr = 0xabcdu;
    draw.tex[0].raw = 0x1234u;
    draw.tex[0].addr = 3;
    int repeat = vp_sampler(&draw, 0);
    assert(heap[repeat].AddressU == D3D12_TEXTURE_ADDRESS_MODE_WRAP);
    draw.tex[1] = draw.tex[0];
    int clamp = vp_sampler(&draw, 1);
    assert(heap[clamp].AddressU == D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    draw.tex[0].raw++;
    assert(vp_sampler(&draw, 0) == clamp);
    draw.tex[0].raw--;
    draw.fp_addr++;
    assert(vp_sampler(&draw, 0) == clamp);
    draw.fp_addr--;
    assert(vp_sampler(&draw, 0) == repeat);
    s_d3d.samp_n = 2048;
    draw.tex[0].ctrl0 |= 1u << 7;
    assert(vp_sampler(&draw, 0) == 0);
    return 0;
}
int main(void)
{
 if (check_lookup()) return 1;
 D3D12_SAMPLER_DESC d;
 /* Forest vegetation mask: mip filtering is enabled, but the guest clamps
  * both ends to base level. The old unbounded MaxLOD produced black fringes. */
 u32 k[4]={0,0x01032000,0x80000000,0};
 rsx_sampler_desc(k,&d);
 assert(d.MinLOD==0 && d.MaxLOD==0);
 assert(d.Filter==D3D12_FILTER_MIN_MAG_MIP_POINT);
 /* Its colour atlas uses trilinear, a negative bias, and levels 0..9. */
 k[0]=0x40010101;k[1]=0x02063F00;k[2]=0x80048000;
 rsx_sampler_desc(k,&d);
 assert(d.MinLOD==0 && d.MaxLOD==9 && d.MipLODBias==-1);
 assert(d.Filter==D3D12_FILTER_MIN_MAG_MIP_LINEAR);
 /* Fractional LOD endpoints must retain the guest's 8 fractional bits. */
 k[2]=0x80000000u | (384u<<19) | (704u<<7);
 rsx_sampler_desc(k,&d);assert(d.MinLOD==1.5f && d.MaxLOD==2.75f);
 k[1]=0x02022000;rsx_sampler_desc(k,&d);
 assert(d.MinLOD==1.5f && d.MaxLOD==1.5f);
 k[1]=0x02062000;k[2]=0x80000000u | (512u<<19) | (256u<<7);
 rsx_sampler_desc(k,&d);assert(d.MinLOD==2 && d.MaxLOD==2);
 return 0;
}
