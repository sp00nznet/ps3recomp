/* Exercise the real mixer across ring wraps, without starting a device/thread.
 * macOS: clang -std=gnu17 -I include -I /opt/homebrew/include
 *   libs/audio/tests/test_audio_ring.c -L /opt/homebrew/lib -lSDL2
 *   -Wl,-dead_strip -o /tmp/test_audio_ring && /tmp/test_audio_ring
 */
#include "../cellAudio.c"
#include <assert.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}

static uint32_t s_reg_nid;
static void (*s_reg_fn)(ppu_context*);
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*))
{
    (void)name;
    s_reg_nid = nid;
    s_reg_fn = fn;
}

static void put_be_f32(float* dst, float v)
{
    u32 b;
    memcpy(&b, &v, 4);
    b = (b >> 24) | ((b >> 8) & 0xFF00u) | ((b << 8) & 0xFF0000u) | (b << 24);
    memcpy(dst, &b, 4);
}

static s32 set_level(u32 port, double lv)
{
    ppu_context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.gpr[3] = port;
    ctx.gpr[4] = 0xDEAD;
    ctx.fpr[1] = lv;
    s_reg_fn(&ctx);
    return (s32)ctx.gpr[3];
}

int main(void)
{
    vm_base = mmap(NULL, 0x100000000ULL, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(vm_base != MAP_FAILED);
    mutex_init(&s_audio_mutex);
    audio_register_ctx();
    assert(s_reg_nid == 0x56DFE179u && s_reg_fn);
    assert(set_level(0, 0.5) == CELL_AUDIO_ERROR_NOT_INIT);

    /* Mixer scaling: 0.5 scales amplitude, 0.0 is silence (not remapped to 1.0). */
    {
        AudioPortSlot* port = &s_ports[0];
        memset(port, 0, sizeof(*port));
        port->in_use = port->running = 1;
        port->param.nChannel = 2;
        port->param.nBlock = 8;
        port->read_idx_addr = 16;
        port->buffer = calloc(8 * CELL_AUDIO_BLOCK_SAMPLES * 2, sizeof(float));
        assert(port->buffer);
        port->param.level = 0.5f;
        put_be_f32(&port->buffer[0], 0.5f);
        put_be_f32(&port->buffer[1], -0.5f);
        audio_mix_one_block();
        assert(s_mix_buffer[0] == 0.25f && s_mix_buffer[1] == -0.25f);
        port->param.level = 0.0f;
        port->read_index = 0;
        put_be_f32(&port->buffer[0], 0.5f);
        put_be_f32(&port->buffer[1], -0.5f);
        audio_mix_one_block();
        assert(s_mix_buffer[0] == 0.0f && s_mix_buffer[1] == 0.0f);
        free(port->buffer);
    }
    for (unsigned blocks = 8; blocks <= 32; blocks *= 2) {
        AudioPortSlot* port = &s_ports[0];
        memset(port, 0, sizeof(*port));
        port->in_use = port->running = 1;
        port->param.nChannel = 8;
        port->param.nBlock = blocks;
        port->param.level = 1.0f;
        port->read_idx_addr = 16;
        port->buffer = calloc(blocks * CELL_AUDIO_BLOCK_SAMPLES * 8, sizeof(float));
        assert(port->buffer);
        for (unsigned i = 1; i <= blocks * 3; ++i) {
            audio_mix_one_block();
            assert(port->read_index == i);
            assert(vm_read64(16) == i % blocks);
        }
        free(port->buffer);
    }
    memset(s_ports, 0, sizeof(s_ports));
    s_audio_initialized = 1;
    vm_write64(0x100, 8);
    vm_write64(0x108, 32);
    vm_write64(0x60000000, 0x123456789abcdef0ULL);
    for (unsigned i = 0; i < CELL_AUDIO_PORT_MAX; ++i) {
        assert(cellAudioPortOpen((void*)0x100, (void*)0x200) == CELL_OK);
        assert(vm_read32(0x200) == i);
        assert(s_ports[i].port_addr >= 0x58000000);
        assert(s_ports[i].read_idx_addr + 8 <= 0x59000000);
        if (i) assert(s_ports[i].port_addr > s_ports[i-1].read_idx_addr);
        assert(s_ports[i].param.level == 1.0f);
    }
    assert(vm_read64(0x60000000) == 0x123456789abcdef0ULL);
    u64 first = s_ports[0].port_addr;
    assert(cellAudioPortClose(0) == CELL_OK);
    assert(cellAudioPortOpen((void*)0x100, (void*)0x200) == CELL_OK);
    assert(s_ports[0].port_addr == first);
    assert(!s_ports[0].running);
    audio_mix_one_block();
    assert(vm_read64((u32)s_ports[0].read_idx_addr) == 0);
    assert(cellAudioPortStart(0) == CELL_OK);
    assert(cellAudioPortStart(0) == CELL_AUDIO_ERROR_PORT_ALREADY_RUN);
    s_ports[0].read_index = 35;
    s_audio_start_us = 1000000;
    assert(cellAudioGetPortBlockTag(0, 3, (void*)0x300) == CELL_OK);
    assert(vm_read64(0x300) == 35);
    assert(cellAudioGetPortTimestamp(0, 35, (void*)0x308) == CELL_OK);
    assert(vm_read64(0x308) == 1000000 + 35 * 256000000ULL / 48000);
    assert(cellAudioGetPortTimestamp(0, 36, (void*)0x308) == CELL_AUDIO_ERROR_TAG_NOT_FOUND);
    assert(cellAudioGetPortBlockTag(0, 32, (void*)0x300) == CELL_AUDIO_ERROR_PARAM);

    /* INITLEVEL takes param.level (BE float at +0x18). */
    assert(cellAudioPortClose(1) == CELL_OK);
    vm_write64(0x110, CELL_AUDIO_PORTATTR_INITLEVEL);
    vm_write32(0x118, 0x3F000000);        /* 0.5 */
    assert(cellAudioPortOpen((void*)0x100, (void*)0x200) == CELL_OK);
    assert(vm_read32(0x200) == 1 && s_ports[1].param.level == 0.5f);

    /* SetPortLevel: f1 reaches the port, 0.0 mutes the mix, bad input is refused. */
    assert(set_level(0, 0.75) == CELL_OK && s_ports[0].param.level == 0.75f);
    assert(set_level(0, 0.0) == CELL_OK && s_ports[0].param.level == 0.0f);
    s_ports[0].read_index = 0;
    put_be_f32(&s_ports[0].buffer[0], 0.5f);
    put_be_f32(&s_ports[0].buffer[1], -0.5f);
    audio_mix_one_block();
    assert(s_mix_buffer[0] == 0.0f && s_mix_buffer[1] == 0.0f);
    assert(set_level(0, -0.5) == CELL_AUDIO_ERROR_PARAM);
    assert(set_level(0, NAN) == CELL_AUDIO_ERROR_PARAM);
    assert(set_level(0, INFINITY) == CELL_AUDIO_ERROR_PARAM);
    assert(s_ports[0].param.level == 0.0f);
    assert(set_level(CELL_AUDIO_PORT_MAX, 1.0) == CELL_AUDIO_ERROR_PARAM);
    assert(cellAudioPortClose(2) == CELL_OK);
    assert(set_level(2, 1.0) == CELL_AUDIO_ERROR_PORT_NOT_OPEN);
    munmap(vm_base, 0x100000000ULL);
    puts("audio ring: 3 sizes, 3 wraps each passed; port levels passed");
    return 0;
}
