#ifndef RSX_D3D12_PULL_SHADER_H
#define RSX_D3D12_PULL_SHADER_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int pull_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("PS3RECOMP_D3D12_VERTEX_PULL");
        on = e && !strcmp(e, "1");
    }
    return on;
}

/* Round Mersenne denominators like scalar float division, including
 * the most negative CMP encodings. Guest bytes are big endian. */
static const char pull_hlsl[] =
    "uint rsx_swap32(uint w) {\n"
    "    return ((w & 255u) << 24) | ((w & 65280u) << 8) | ((w >> 8) & 65280u) | (w >> 24);\n"
    "}\n"
    "float rsx_vertex_ratio(uint value, uint denominator, int precision) {\n"
    "    if (value == 0u) return 0.0;\n"
    "    if (value == denominator) return 1.0;\n"
    "    int high = firstbithigh(value);\n"
    "    uint significand = value << (23 - high);\n"
    "    significand += (significand + denominator / 2u) / denominator;\n"
    "    return asfloat((uint(high - precision + 127) << 23) + (significand - 0x800000u));\n"
    "}\n"
    "float rsx_vertex_signed_ratio(int value, uint denominator, int precision) {\n"
    "    float positive = rsx_vertex_ratio(uint(abs(value)), denominator, precision);\n"
    "    return value < 0 ? -positive : positive;\n"
    "}\n"
    "float4 rsx_raw_cmp32(uint raw) {\n"
    "    uint w = rsx_swap32(raw);\n"
    "    int x = asint(w << 21) >> 21;\n"
    "    int y = asint((w >> 11) << 21) >> 21;\n"
    "    int z = asint(w) >> 22;\n"
    "    return float4(rsx_vertex_signed_ratio(x, 1023u, 10), rsx_vertex_signed_ratio(y, 1023u, 10),\n"
    "                  rsx_vertex_signed_ratio(z, 511u, 9), 1.0);\n"
    "}\n"
    "ByteAddressBuffer es_vb:register(t20);\n"
    "cbuffer Pull:register(b2) { uint4 es_desc[16]; float4 es_default[16]; };\n"
    "uint es_ld(uint a) { uint b=a&~3u,s=(a&3u)*8u,w=es_vb.Load(b); if(!s)return w; return "
    "(w>>s)|(es_vb.Load(b+4u)<<(32u-s)); }\n"
    "uint es_h(uint a) { uint w=es_ld(a); return ((w&255u)<<8)|((w>>8)&255u); }\n"
    "float es_half(uint h) { uint s=(h>>15)<<31,e=(h>>10)&31u,m=h&1023u; return "
    "asfloat(e==0u?s:e==31u?s|0x7f800000u|(m<<13):s|((e+112u)<<23)|(m<<13)); }\n"
    "float4 es_fetch(uint i,uint vi) {\n"
    "uint4 d=es_desc[i];if(!d.w)return es_default[i];uint a=d.x+vi*d.y,t=d.z&15u,n=d.z>>4;\n"
    "if(t==6u)return rsx_raw_cmp32(es_ld(a));float4 v=float4(0,0,0,1);\n"
    "[unroll] for(uint k=0u;k<4u;k++)if(k<n){float f;\n"
    "if(t==2u)f=asfloat(rsx_swap32(es_ld(a+4u*k)));else if(t==3u)f=es_half(es_h(a+2u*k));\n"
    "else if(t==4u)f=rsx_vertex_ratio(es_ld(a+k)&255u,255u,8);else if(t==7u)f=float(es_ld(a+k)&255u);\n"
    "else {int "
    "s=int(es_h(a+2u*k)<<16)>>16;f=t==1u?rsx_vertex_signed_ratio(s,32767u,15):float(s);}v[k]=f;}return "
    "v;}\n";
static int pull_replace(char *s, size_t cap, const char *old, const char *value)
{
    char *p = strstr(s, old);
    if (!p)
        return 0;
    size_t a = strlen(old), b = strlen(value), n = strlen(s);
    if (n - a + b + 1 > cap)
        return 0;
    memmove(p + b, p + a, strlen(p + a) + 1);
    memcpy(p, value, b);
    return 1;
}
static int pull_patch(char *text, size_t cap)
{
    const char *begin = strstr(text, "struct VSInput {");
    if (!begin)
        return 0;
    const char *end = strstr(begin, "};");
    if (!end || (size_t)(end - begin) > 4093)
        return 0;
    char old[4096];
    memcpy(old, begin, end - begin + 2);
    old[end - begin + 2] = 0;
    if (!pull_replace(text, cap, old, "struct VSInput { uint vertex_id:SV_VertexID; };"))
        return 0;
    for (unsigned a = 0; a < 16; a++) {
        char f[48];
        snprintf(f, sizeof f, "v[%u]=input.a%u;", a, a);
        if (!pull_replace(text, cap, f, ""))
            return 0;
    }
    const char *anchor = "VSOutput main(VSInput input) {";
    char *q = strstr(text, anchor);
    if (!q)
        return 0;
    size_t n = strlen(pull_hlsl), left = strlen(q);
    if (strlen(text) + n + 1 > cap)
        return 0;
    memmove(q + n, q, left + 1);
    memcpy(q, pull_hlsl, n);
    return pull_replace(text, cap, "float4 v[16];",
                        "float4 v[16]; [loop] for(uint _es_i=0;_es_i<16;_es_i++) "
                        "v[_es_i]=es_fetch(_es_i,input.vertex_id);");
}
#endif
