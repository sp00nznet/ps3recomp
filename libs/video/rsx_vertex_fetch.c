/*
 * ps3recomp - RSX guest vertex fetch (see rsx_vertex_fetch.h)
 */
#include "rsx_vertex_fetch.h"
#include "rsx_vertex_formats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

float rsx_rd_bef(const u8* p)
{
    u32 w; memcpy(&w, p, 4);
    w = ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
        ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
    float f; memcpy(&f, &w, 4); return f;
}

float rsx_rd_half_be(const u8* p)
{
    u16 h = (u16)((p[0] << 8) | p[1]);
    u32 sgn = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu, f;
    if (exp == 0)        f = sgn << 31;
    else if (exp == 31)  f = (sgn << 31) | 0x7F800000u | (man << 13);
    else                 f = (sgn << 31) | ((exp - 15u + 127u) << 23) | (man << 13);
    float o; memcpy(&o, &f, 4); return o;
}

static void rsx_decode_array(const u8* p, u32 type, u32 n, int idx, const rsx_vertex_attrib* attr, float out[4]);

void rsx_fetch_attrib(const rsx_state* st, int idx, u32 vi, float out[4])
{
    /* A disabled attribute array feeds the CONSTANT vertex attribute register
     * (NV4097_SET_VERTEX_DATA4F_M), not zero -- same rule as glColor4f with
     * the colour array off. Defaulting these to black multiplied Rubber
     * Ducky's duck texture away in the fragment program. Components the array
     * does not supply (size < 4) keep the register's value too. */
    out[0] = st->vertex_data4f[idx][0];
    out[1] = st->vertex_data4f[idx][1];
    out[2] = st->vertex_data4f[idx][2];
    out[3] = st->vertex_data4f[idx][3];

    const rsx_vertex_attrib* a = &st->vertex_attribs[idx];
    if (!a->enabled) return;
    const u8* p;
    if (st->inline_stride) {
        /* No array offset, base index or frequency applies to FIFO data. */
        if (vi >= st->inline_bytes / st->inline_stride) return;
        p = st->inline_data + vi * st->inline_stride + st->inline_offset[idx];
    } else {
        if (!a->stride || !vm_base) return;

        /* Vertex frequency divisor (instancing). An ordinary array
         * (rsx_vertex_freq_plain: freq 0, or 1 with DIVIDE) is per-vertex.
         * Otherwise the element index is either vertex/freq (DIVIDE: per-instance
         * data advances once per freq verts) or vertex%freq (MODULO: a mesh
         * repeats every freq verts). NV4097_SET_FREQUENCY_DIVIDER_OPERATION's
         * per-attribute bit selects MODULO. DeferredShading's cube rings need
         * this: the shared cube mesh is MODULO, the per-instance transform in
         * attrib9 is DIVIDE -- without it attrib9 advanced every vertex and the
         * instanced cubes drew with garbage transforms (only the baseplate,
         * which isn't instanced, survived). */
        u32 ei = vi;
        if (!rsx_vertex_freq_plain(a->frequency,
                                   (st->frequency_divider_op >> idx) & 1u)) {
            static int nofreq = -1;                 /* VP_NOFREQ: instancing kill-switch */
            if (nofreq < 0) nofreq = getenv("VP_NOFREQ") ? 1 : 0;
            if (!nofreq)
                ei = (st->frequency_divider_op & (1u << idx))
                         ? (vi % a->frequency)      /* MODULO: repeat mesh */
                         : (vi / a->frequency);     /* DIVIDE: per-instance */
        }

        /* Bit 31 of the vertex-array OFFSET selects the context DMA: 0 = LOCAL
         * (VRAM), 1 = MAIN (IO-mapped system memory). Resolve LOCAL as local --
         * routing it through cellGcmResolveOffset lets the IO table win for any
         * offset whose page the IO region also covers. One title's vertex arrays
         * sit at offsets like 0x4480, shadowed by its 1MB IO window at 0x11100000:
         * the array was uploaded to VRAM 0xC0004480 but resolved to main
         * 0x11104480, which is empty -- so every INDEXED mesh fetched zeros and
         * collapsed to the origin, while non-indexed geometry whose arrays lie
         * outside the shadowed pages drew fine. */
        u32 off = (a->offset & 0x7FFFFFFFu) + ei * a->stride;
        p = vm_base + ((a->offset & 0x80000000u)
            ? cellGcmResolveLocated(0, off)   /* MAIN:  IO offset table          */
            : cellGcmResolveLocated(1, off)); /* LOCAL: VRAM, never the IO table */
    }

    u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
    rsx_decode_array(p, a->type, n, idx, a, out);
}

static void rsx_decode_array(const u8* p, u32 type, u32 n, int idx, const rsx_vertex_attrib* attr, float out[4])
{
    switch (type) {
    case 2: /* CELL_GCM_VERTEX_F: float32 BE */
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_bef(p + k * 4);
        break;
    case 3: /* SF: half float BE */
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_half_be(p + k * 2);
        break;
    case 4: /* UB: u8 normalized [0,1] */
        for (u32 k = 0; k < n; k++) out[k] = p[k] / 255.0f;
        break;
    case 1: /* S1: s16 normalized [-1,1] */
        for (u32 k = 0; k < n; k++) {
            s16 s = (s16)((p[k*2] << 8) | p[k*2+1]);
            out[k] = (float)s / 32767.0f;
        }
        break;
    case 5: /* S32K: s16 integer */
        for (u32 k = 0; k < n; k++)
            out[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]);
        break;
    case 6: /* CMP: one big-endian word, x and y signed 11 bits, z signed 10,
             * normalized. It fell to the float default, so a mesh with
             * compressed normals was lit from garbage. Same decode as
             * rsx_vertex_compact.c and rsx_live_draw.c. */
        {
            const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
            s32 x = (s32)(w & 0x7FF);          if (x & 0x400) x -= 0x800;
            s32 y = (s32)((w >> 11) & 0x7FF); if (y & 0x400) y -= 0x800;
            s32 z = (s32)((w >> 22) & 0x3FF); if (z & 0x200) z -= 0x400;
            out[0] = (float)x / 1023.0f;
            out[1] = (float)y / 1023.0f;
            out[2] = (float)z / 511.0f;
            out[3] = 1.0f;
            n = 4;
        }
        break;
    case 7: /* UB256: u8 unnormalized */
        for (u32 k = 0; k < n; k++) out[k] = (float)p[k];
        break;
    default:
        { static int t = -1; if (t < 0) t = getenv("VTX_TYPEDBG") ? 1 : 0;
          if (t) { static u32 seen = 0;
              if (!(seen & (1u << (type & 31)))) { seen |= 1u << (type & 31);
                  fprintf(stderr, "[VTXTYPE] UNHANDLED type=%u attr=%d size=%u stride=%u\n",
                          type, idx, attr ? attr->size : n, attr ? attr->stride : 0); } } }
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_bef(p + k * 4);
        break;
    }

    /* When an attribute array is enabled with fewer than 4 components,
     * missing components expand according to standard graphics hardware rules:
     * missing y,z = 0.0, missing w = 1.0. A game may clear the constant
     * register vertex_data4f to all zeros; leaving w=0 on a 3-component position
     * array drops translation in the vertex shader and produces clip-space w=0,
     * which causes the hardware clipper to discard every vertex. */
    if (n < 4) out[3] = 1.0f;
    if (n < 3) out[2] = 0.0f;
    if (n < 2) out[1] = 0.0f;
}

/* Prepare layout only. Guest bytes are still loaded on each fetch. */
void rsx_prepare_nonfloat(const rsx_state* st, rsx_array_layout layout[16])
{
    for (int i = 0; i < 16; ++i) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        rsx_array_layout* l = &layout[i];
        l->stride = 0;
        if (!a->enabled || !a->stride || a->type == 2 || !a->type || a->type > 7 ||
            !rsx_vertex_freq_plain(a->frequency, (st->frequency_divider_op >> i) & 1u))
            continue;
        l->local = !(a->offset & 0x80000000u);
        l->base = a->offset & 0x7fffffffu;
        /* LOCAL is a fixed base plus offset. MAIN may cross an IO page
         * boundary and still needs a fresh translation per vertex. */
        if (l->local) l->base = cellGcmResolveLocated(1, l->base);
        l->stride = a->stride;
        l->type = a->type;
        l->size = a->size && a->size <= 4 ? a->size : 4;
    }
}

void rsx_fetch_nonfloat(const rsx_array_layout* l, u32 vi, float out[4])
{
    u32 address = l->base + vi * l->stride;
    if (!l->local) address = cellGcmResolveLocated(0, address);
    rsx_decode_array(vm_base + address, l->type, l->size, 0, NULL, out);
}
