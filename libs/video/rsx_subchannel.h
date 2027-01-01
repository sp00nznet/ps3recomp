/* Which engine a FIFO subchannel drives: does a method on it belong to the 3D
 * object (NV4097)?
 *
 * The subchannel is a binding slot, not an engine selector: SET_OBJECT (method
 * 0) binds an object to it. The engines share method offsets, so a word handed
 * to the wrong one is lost and does damage where it lands. NV3062's pitch and
 * offsets (0x0304-0x030C) are the 3D alpha test enable, function and
 * reference: a transfer between two draws switched the alpha test off, and
 * Folklore's leaf cards drew as black boxes. NV0039's copy command
 * (0x030C-0x0328) is the blend, colour mask and stencil state.
 *
 *   subchannel 0                      3D
 *   it and subchannel 0 both bound    3D if they hold the same object
 *   anything else                     libgcm's layout: NV0039 on 1, NV3062 on
 *                                     3, NV309E on 4, NV308A on 5, NV3089 on 6
 *
 * The HLE cellGcmInit never sends SET_OBJECT, so for most titles nothing is
 * bound and libgcm's layout is the rule that applies. A binding is only
 * trusted when there is a subchannel 0 binding to compare it with, so a title
 * that binds its own 2D objects cannot put their methods back on 3D state.
 * For a title that sends NV4097 methods elsewhere without both bindings:
 * GCM_SUBCH1_2D=0 makes subchannel 1 3D, GCM_SUBCH_UNBOUND_3D=1 makes 2..6 3D.
 * Known limit: a title that binds NV4097 on a second subchannel under a
 * different handle from subchannel 0's has that subchannel kept apart from the
 * 3D state.
 *
 * djrobson5's rule (#815), used by the FIFO walker (cellGcmSys.c) and by the
 * draw engine for hosts that feed it from a walker of their own. */
#ifndef RSX_SUBCHANNEL_H
#define RSX_SUBCHANNEL_H

#include <stdint.h>
#include <stdlib.h>

typedef struct rsx_subchannels {
    uint32_t object[8];
    uint8_t  bound[8];
} rsx_subchannels;

/* `method` and `arg`: the word being routed (or a command's first), whose
 * SET_OBJECT is noted here. */
static inline int rsx_subchannel_is_3d(rsx_subchannels* s, uint32_t subch, uint32_t method, uint32_t arg)
{
    if (subch == 7) return 0;       /* driver methods: part of the address, no binding */
    if ((method & 0x1FFCu) == 0u) { s->object[subch] = arg; s->bound[subch] = 1; }
    if (subch == 0) return 1;
    if (s->bound[subch] && s->bound[0]) return s->object[subch] == s->object[0];
    static int one_3d = -1, unbound_3d = -1;
    if (one_3d < 0) { const char* e = getenv("GCM_SUBCH1_2D"); one_3d = e && atoi(e) == 0; }
    if (unbound_3d < 0) { const char* e = getenv("GCM_SUBCH_UNBOUND_3D"); unbound_3d = e && atoi(e) != 0; }
    return subch == 1 ? one_3d : unbound_3d;
}

#endif /* RSX_SUBCHANNEL_H */
