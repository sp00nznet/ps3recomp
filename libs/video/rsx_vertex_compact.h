/*
 * ps3recomp - compact CPU vertex-fetch planning for the live RSX renderer
 *
 * The legacy renderer expands every guest attribute into a 16 x float4
 * vertex.  This helper preserves the same conversion rules while allowing a
 * caller to fetch only the attributes statically read by the active vertex
 * program.  It is D3D12-independent so format/bounds behavior can be tested
 * without creating a device.
 */
#ifndef PS3RECOMP_RSX_VERTEX_COMPACT_H
#define PS3RECOMP_RSX_VERTEX_COMPACT_H

#include "rsx_dispatch.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef const u8* (*rsx_vertex_guest_ptr_fn)(
    void* user, u32 location, u32 offset, u32 min_bytes);

typedef struct rsx_vertex_layout_plan {
    u32 mask;
    u32 stride;
    u8 count;
    u8 attrs[RSX_DSP_NUM_VERTEX_ATTR];
    s8 slot_by_attr[RSX_DSP_NUM_VERTEX_ATTR];
} rsx_vertex_layout_plan;

typedef struct rsx_vertex_ref {
    u32 vertex_id;
    u32 base_index;
} rsx_vertex_ref;

typedef struct rsx_vertex_remap_slot {
    u64 key;
    u32 value;
    u32 generation;
} rsx_vertex_remap_slot;

/* PS3RECOMP_REMAP_FAST: a small, per-draw memo of the references seen most
 * recently. An indexed mesh repeats vertices within a few triangles, so most
 * duplicates can be answered without probing the (larger, cache-cold) open
 * addressing table. Direct-mapped; a collision only costs a big-table probe,
 * so the answer is identical with the memo on or off. */
#define RSX_VERTEX_REMAP_MICRO_BITS 10
#define RSX_VERTEX_REMAP_MICRO (1u << RSX_VERTEX_REMAP_MICRO_BITS)
typedef struct rsx_vertex_remap_micro_slot {
    u64 key;
    u32 value;
    u32 generation;
} rsx_vertex_remap_micro_slot;

typedef struct rsx_vertex_remap_flat_slot {
    u32 generation;
    u32 value;
} rsx_vertex_remap_flat_slot;

typedef struct rsx_vertex_remap {
    u32* occurrence_to_unique;
    u32 occurrence_capacity;
    rsx_vertex_remap_slot* slots;
    u32 slot_capacity;
    u32 generation;
    rsx_vertex_remap_micro_slot micro[RSX_VERTEX_REMAP_MICRO];
    u32 micro_generation;
    rsx_vertex_remap_flat_slot* flat; /* PS3RECOMP_REMAP_FLAT: id - min -> unique */
    u32 flat_capacity;
    u32 flat_generation;
} rsx_vertex_remap;

typedef struct rsx_vertex_fetch_attr {
    rsx_dsp_vertex_attr desc;
    u32 elem_size;
    u32 stride;
    float default_value[4];
    const u8* stable_base;
    u32 stable_first;
    u32 stable_last;
} rsx_vertex_fetch_attr;

typedef struct rsx_vertex_fetch_plan {
    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_attr attr[RSX_DSP_NUM_VERTEX_ATTR];
    u32 base_offset;
    u32 divider_mask;
    rsx_vertex_guest_ptr_fn guest_ptr;
    void* guest_user;
    /* INLINE_ARRAY source: when set, the vertices came down the FIFO and the
     * array offsets/locations mean nothing -- every attribute is read out of
     * this stream instead. See rsx_vertex_inline_layout. */
    const u8* inline_data;
    u32 inline_bytes;
    u32 inline_off[RSX_DSP_NUM_VERTEX_ATTR]; /* byte offset within a vertex */
    u32 inline_stride;                       /* decoded once, at _init      */
} rsx_vertex_fetch_plan;

/* Deterministic ascending-register layout; each selected register remains a
 * float4 and retains its original ATTR semantic index. */
void rsx_vertex_layout_plan_init(
    rsx_vertex_layout_plan* plan, u32 input_mask);

/* Byte offset of each attribute within one INLINE_ARRAY vertex, and the
 * vertex size as the return value.
 *
 * An inline stream carries no per-array offset registers -- the only thing
 * that says where an attribute sits is the VTXFMT declaration, and the
 * hardware rule is that the ENABLED attributes pack in ascending register
 * order. The declared stride wins over the packed size when the two differ
 * (a format may pad); the packed size is the fallback when no enabled array
 * declares a stride. Shared so the hoisted, legacy and reference fetch paths
 * cannot drift on it. */
u32 rsx_vertex_inline_layout(
    const rsx_dispatch* rsx, u32 offsets[RSX_DSP_NUM_VERTEX_ATTR]);

/* Point a plan at an INLINE_ARRAY stream instead of guest memory. Call
 * between _init and _prepare; a NULL `data` leaves the plan reading guest
 * memory, so an ordinary draw can call it unconditionally and pay nothing. */
void rsx_vertex_fetch_plan_set_inline(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const u8* data, u32 bytes);

/* Renderer default for a disabled attribute. The legacy white ATTR3 fallback
 * applies only before a current color has been explicitly written. Shared by
 * the compact and legacy fetch paths. */
void rsx_vertex_fetch_default(const rsx_dispatch* rsx, u32 attr, float out[4]);

/* Decode all 16 descriptors/defaults once for a draw. */
void rsx_vertex_fetch_plan_init(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user);

/* Attempt one bounds-checked contiguous mapping per used attribute.  Any
 * attribute whose complete span is not contiguous safely falls back to the
 * legacy per-element resolver in rsx_vertex_fetch_one. */
void rsx_vertex_fetch_plan_prepare(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count);

/* Fetch one compact vertex in layout order.  Disabled attributes use their
 * RSX current/default value.  Enabled non-position attributes retain the
 * legacy fallback-to-default behavior on an unsupported/invalid fetch; an
 * invalid enabled ATTR0 remains fatal. */
int rsx_vertex_fetch_one(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* ref, u8* out);

/* rsx_vertex_fetch_one for refs[0..count) into consecutive compact vertices
 * at out (layout.stride apart), with the same values and the same failure:
 * 0 when some vertex's enabled ATTR0 cannot be fetched. Goes through the
 * vertices in small blocks, each attribute of a block in a loop of its own
 * for its format. */
int rsx_vertex_fetch_many(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out);

/* rsx_vertex_fetch_many into memory the CPU only writes and something else
 * reads -- a GPU's mapped vertex ring, possibly uncached and write-combined.
 * Each block is assembled in cache and written out whole and in order with
 * non-temporal stores, so no line of out is read, or written twice. The same
 * bytes and the same failure; out 16-byte aligned (otherwise, or without
 * SSE4.1, it is rsx_vertex_fetch_many). */
int rsx_vertex_fetch_many_stream(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out);

/* 1 when rsx_vertex_fetch_many over the references the plan was prepared
 * with (or a prefix of them) may return 0: ATTR0 is read and its array has
 * no stable span, comes from an INLINE_ARRAY stream, or has a type no decoder
 * knows. 0 means it cannot fail, so a caller may put the conversion off until
 * it has somewhere to write it. */
int rsx_vertex_fetch_plan_can_fail(const rsx_vertex_fetch_plan* plan);

/* FNV-1a identity of a reference list, exactly as the draw engine's memo
 * keys use it: one native 64-bit word per 8-byte reference, then the count
 * byte-wise. rsx_vertex_refs_hash_fold() produces the same value while the
 * list is being built (one reference at a time), so a renderer can avoid a
 * second pass over a 100k-reference list. */
u64 rsx_vertex_refs_hash(const rsx_vertex_ref* refs, u32 n);
u64 rsx_vertex_refs_hash_fold(u64 h, u32 vertex_id, u32 base_index);
#define RSX_VERTEX_REFS_HASH_BASIS 1469598103934665603ull

/* Collapse repeated (vertex_id, base_index) references in first-use order.
 * refs is rewritten in place with the unique prefix.  The occurrence map
 * remains valid until the next call using the same remap object. */
int rsx_vertex_remap_build(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count);

u32 rsx_vertex_remap_index(
    const rsx_vertex_remap* remap, u32 occurrence);

void rsx_vertex_remap_destroy(rsx_vertex_remap* remap);

/* Forget the cached PS3RECOMP_REMAP_FAST/REMAP_DIRECT/REMAP_FLAT environment
 * answers (for unit tests toggling env vars within one process). */
void rsx_vertex_remap_reload_env(void);

/* Select the live renderer's triangle topology path.  A remapped triangle
 * list must use an index buffer to reconstruct duplicate occurrences, just
 * like converted strips, fans, and quads.  Returns zero for unsupported
 * primitive classes. */
int rsx_vertex_topology_plan(
    u32 primitive, int refs_remapped, int* indexed);

/* Public for focused format/endian tests. */
int rsx_vertex_decode_element(
    u32 type, u32 size, const u8* source, float out[4]);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VERTEX_COMPACT_H */
