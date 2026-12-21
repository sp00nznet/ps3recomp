#ifndef RSX_D3D12_FP_SOURCE_H
#define RSX_D3D12_FP_SOURCE_H

/* Render-thread only, like vp_get_fp_pso's existing HLSL buffer.
 * Cache the generated source before all debug postprocessing.
 * Hash is a cheap rejection only. Require every input byte including
 * the inline payload, the bounded length, effective control and cube bits.
 * No borrowed storage, bytecode, device or shader references. */
#define FP_TEXT_SLOTS 48u
#define FP_TEXT_INPUT 4096u
#define FP_TEXT_BYTES 65536u

typedef struct {
    u32 size, hash, ctrl, cube, length;
    int count;
    u8 program[FP_TEXT_INPUT];
    char text[FP_TEXT_BYTES];
} fp_text_item;

static fp_text_item fp_text_slots[FP_TEXT_SLOTS];
static u32 fp_text_next;
static int fp_text_enabled = -1;

static void fp_text_init(void)
{
    const char* env = getenv("PS3RECOMP_D3D12_FP_SOURCE_CACHE");
    fp_text_enabled = env && !strcmp(env, "1");
    const char* const debug[] = {"RSX_FP_DEBUG", "FP_ONE",    "FP_SHOW",     "FP_FORCE",
                                 "FP_PICK",      "FP_TEX",    "FP_KILL",     "FP_IDCOLOR",
                                 "FP_DUMP",      "FP_LIST",   "FP_CONSTBUF", "RSX_FP_CTRL_AUTO",
                                 "FP_TEX_UV",    "FP_TEX_FP", NULL};
    for (int i = 0; debug[i]; i++)
        if (getenv(debug[i]))
            fp_text_enabled = 0;
}

static int fp_text_translate(const u8* program, u32 size, u32 hash, u32 ctrl, u32 cube, char* text,
                             u32 capacity)
{
    if (fp_text_enabled < 0)
        fp_text_init();
    if (!fp_text_enabled || !size || size > FP_TEXT_INPUT)
        return rsx_fp_decompile_d3d12_units(program, size, ctrl, cube, 0, text, capacity);

    for (u32 i = 0; i < FP_TEXT_SLOTS; i++) {
        const fp_text_item* item = &fp_text_slots[i];
        if (item->size == size && item->hash == hash && item->ctrl == ctrl && item->cube == cube &&
            item->length < capacity && !memcmp(item->program, program, size)) {
            memcpy(text, item->text, item->length + 1);
            return item->count;
        }
    }

    /* Keep the cached bytes and generated text from the same snapshot.
     * Preserve the legacy compiler's cube handling and apply unnormalized
     * coordinate scaling to the caller's scratch copy on every use. */
    u8 snapshot[FP_TEXT_INPUT];
    memcpy(snapshot, program, size);
    if (rsx_fp_program_size(snapshot, size) != size)
        return rsx_fp_decompile_d3d12_units(program, size, ctrl, cube, 0, text, capacity);
    int count = rsx_fp_decompile_d3d12_units(snapshot, size, ctrl, cube, 0, text, capacity);
    if (count <= 0)
        return count;
    size_t length = strlen(text);
    if (length && length < FP_TEXT_BYTES) {
        fp_text_item* item = &fp_text_slots[fp_text_next];
        fp_text_next = (fp_text_next + 1) % FP_TEXT_SLOTS;
        item->size = size;
        item->ctrl = ctrl;
        item->cube = cube;
        item->hash = hash;
        item->count = count;
        item->length = (u32)length;
        memcpy(item->program, snapshot, size);
        memcpy(item->text, text, length + 1);
    }
    return count;
}

#endif
