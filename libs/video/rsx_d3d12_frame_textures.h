/* Index only textures already pinned in this frame. No deletion or
 * replacement is possible until the next reset. This makes an absent
 * key conclusive once every upload slot has been consumed. */
#ifndef RSX_D3D12_FRAME_TEXTURES_H
#define RSX_D3D12_FRAME_TEXTURES_H

typedef struct {
    unsigned short ids[2 * VP_TEX_SLOTS]; /* slot + 1, zero ends a probe */
    unsigned count;
} FrameTextures;

static unsigned frame_texture_bucket(u32 off)
{
    return (((off ^ (off >> 16)) * 2654435761u) >> 16) % (2 * VP_TEX_SLOTS);
}

static int frame_texture_find(const FrameTextures* index, const VPTexSlot* slots,
                              u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips, u32 pitch)
{
    unsigned pos = frame_texture_bucket(off);
    while (index->ids[pos]) {
        unsigned id = index->ids[pos] - 1;
        const VPTexSlot* c = &slots[id];
        if (c->used && c->res && c->key == off && c->w == w && c->h == h && c->fmt == fmt &&
            c->cube == cube && c->requested_mips == mips && c->pitch == pitch)
            return (int)id;
        pos = (pos + 1) % (2 * VP_TEX_SLOTS);
    }
    return -1;
}

/* Called only after successful validation or upload. A used texture
 * cannot change identity, and at most VP_TEX_SLOTS entries are pinned. */
static void frame_texture_pin(FrameTextures* index, VPTexSlot* slots, unsigned id)
{
    VPTexSlot* c = &slots[id];
    if (c->used) return;
    unsigned pos = frame_texture_bucket(c->key);
    while (index->ids[pos]) pos = (pos + 1) % (2 * VP_TEX_SLOTS);
    index->ids[pos] = (unsigned short)(id + 1);
    ++index->count;
    c->used = 1;
}
#endif
