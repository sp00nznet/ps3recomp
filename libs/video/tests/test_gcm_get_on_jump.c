/* The control register's get follows the walker across a JUMP (cellGcmSys.c).
 *
 * On the RSX, get is the fetch pointer: a title polling it sees the GPU leave
 * a segment as soon as the JUMP out of it is taken. The walker used to publish
 * get only at the end of a drain pass, which on a slow host comes tens of
 * milliseconds after the JUMP, so a title waiting for the RSX to leave a
 * segment before it reuses that segment waited for the whole pass.
 *
 * Segment A (io 0x0000) runs a probe method, then JUMPs to segment B
 * (io 0x8000), which runs two more; put is after them. The probe stub reads
 * get each time: in A it is where the pass started, in B it must already be
 * B's start. A self-JUMP (park) publishes nothing, and get ends at put.
 *
 * Also here: the ring's two recycle paths, the callback's and the walker's own
 * for a title that writes past `end`.
 *
 * gcc -std=gnu17 -I include -I libs/video
 *   libs/video/tests/test_gcm_get_on_jump.c -ffunction-sections
 *   -fdata-sections -Wl,--gc-sections -pthread -o /tmp/test_gcm_get_on_jump
 *   (clang on macOS: -Wl,-dead_strip)
 */
#include "../cellGcmSys.c"
#include "../rsx_tiling.c"
#include <stdio.h>
#include <stdlib.h>
/* GCM_REPORT_SPU_HOLD_MS asks the SPU task layer whether a task round is
 * running; there are no SPU tasks here. */
int spu_taskset_round_busy(uint32_t* ts, uint32_t* tid) { (void)ts; (void)tid; return 0; }
uint8_t* vm_base;
uint64_t ps3_system_time_us(void) { return 0; }   /* sys_timer.c */
void ps3_clock_frame_mark(void) {}   /* sys_timer.c: flip = frame boundary */
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
ps3_guest_caller_fn g_ps3_guest_caller;
/* The walker's other consumers: no graphics backend, no lifted program. */
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
u32 g_rsx_last_reference;
void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
void ppu_dump_bctrl_ring(uint32_t n, const char* why) { (void)n; (void)why; }
void ppu_dump_guest_stack(ppu_context* c, const char* why) { (void)c; (void)why; }
void rsx_state_init(rsx_state* state) { (void)state; }
/* Records where the control register's get stood when each probe method ran. */
#define PROBE_METHOD 0x1EE0u
static u32 seen_get[8], seen_n;
/* No microcode or constant runs here: the walker hands every word to
 * rsx_process_method instead. */
int  rsx_process_vp_run(rsx_state* state, u32 method, const u8* src, u32 count)
{ (void)state; (void)method; (void)src; (void)count; return 0; }
int  rsx_process_method(rsx_state* state, u32 method, u32 data)
{
    (void)state;
    if (method == PROBE_METHOD && data < 8) { seen_get[data] = vm_read32(GCM_CONTROL_GUEST_ADDR + 4); seen_n++; }
    return 0;
}
int  rsx_draw_engine_enabled(void) { return 0; }
rsx_backend* rsx_get_backend(void) { return NULL; }
void rsx_draw_engine_method(u32 method, u32 arg) { (void)method; (void)arg; }
void rsx_draw_engine_note_flip(u32 buffer_id) { (void)buffer_id; }
void rsx_draw_engine_guest_read(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }
void rsx_draw_engine_guest_wrote(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }
int  rsx_live_draw_enabled(void) { return 0; }
void rsx_live_draw_set_present_interval(int n) { (void)n; }
void rsx_live_draw_method(u32 method, u32 arg) { (void)method; (void)arg; }
int  rsx_live_draw_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 w, u32 h)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)w; (void)h; return 0; }
void rsx_live_draw_note_resolve(u32 a, u32 b, u32 c, u32 d) { (void)a; (void)b; (void)c; (void)d; }
int  rsx_live_draw_resolve_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h,
                                u32 i, u32 j, u32 k, u32 l)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; return 0; }

void rsx_draw_engine_set_display_buffer(u32 id, u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{ (void)id; (void)location; (void)offset; (void)pitch; (void)w; (void)h; }

void rsx_raise_user_cmd(uint32_t arg) { (void)arg; }

#define IO_ADDR   0x00100000u
#define IO_SIZE   0x00100000u
#define CMD_SIZE  0x00010000u
#define SEG_B     0x00008000u

static uint32_t g_heap = 0x00400000u;
static u32 host_alloc(u32 size, u32 align)
{
    if (!align) align = 4;
    g_heap = (g_heap + align - 1u) & ~(align - 1u);
    u32 r = g_heap;
    g_heap += size;
    return r;
}
static void gw32(uint32_t ea, uint32_t v)
{
    uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void host_w32(u32 ea, u32 v) { gw32(ea, v); }

static int fails;
static void check(int ok, const char* what)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}

/* One method, count 1, subchannel 0. */
static u32 put_probe(u32 io, u32 arg)
{
    gw32(IO_ADDR + io, (1u << 18) | PROBE_METHOD);
    gw32(IO_ADDR + io + 4, arg);
    return io + 8;
}

/* Run a real walker concurrently with the producer. Never reset GET or
 * inject a jump acknowledgement while the callback owns the ring. */
static atomic_int stop_walker;
static DWORD WINAPI drain_ring(void* unused)
{
    (void)unused;
    while (!atomic_load(&stop_walker)) {
        cellGcm_rsx_process_fifo();
        Sleep(1);
    }
    return 0;
}

static void check_recycle(u32 ctrl, u32 start_get)
{
    const u32 ctx = host_alloc(16, 4);
    u32 end = put_probe(0, 3);
    end = put_probe(end, 4);
    gw32(ctx, IO_ADDR);
    gw32(ctx + 4, IO_ADDR + CMD_SIZE - 4);
    gw32(ctx + 8, IO_ADDR + end);
    s_fifo_getoff = start_get;
    vm_write32(ctrl + 4, start_get);
    vm_write32(ctrl, start_get);
    seen_n = 0;
    const u32 jumps = s_fifo_back_jumps;
    atomic_store(&stop_walker, 0);
    HANDLE worker = CreateThread(NULL, 0, drain_ring, NULL, 0, NULL);
    if (!worker) { check(0, "start walker"); return; }
    cellGcm_fifo_recycle(ctx);
    atomic_store(&stop_walker, 1);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    check(seen_n == (start_get == 0 ? 2u : 1u), "consume the unprocessed tail exactly once");
    check(s_fifo_back_jumps == jumps + 1, "the walker follows one backward jump");
    check(vm_read32(ctrl) == 0 && vm_read32(ctrl + 4) == 0, "PUT and GET agree at the ring start");
    check(vm_read32(ctx + 8) == IO_ADDR && !s_fifo_recycle_waiting, "write head released");
    cellGcm_fifo_recycle(ctx);
    check(s_fifo_back_jumps == jumps + 1 && vm_read32(ctrl) == 0, "empty recycle changes nothing");
}

/* The walker recycles the buffer of a title that wrote past `end`. It reads the
 * context while the title may be moving it to the next block: an old `end` with
 * the new `current` is not an overrun. */
static void check_overrun(u32 ctx_out, u32 ctrl)
{
    const u32 ctx = host_alloc(16, 4), a = IO_ADDR + SEG_B, b = a + 0x1000u;
    const u32 put = put_probe(SEG_B, 5);
    gw32(ctx_out, ctx);
    s_fifo_getoff = put;
    vm_write32(ctrl + 4, put);
    vm_write32(ctrl, put);

    gw32(ctx, a); gw32(ctx + 4, b - 8); gw32(ctx + 8, b);           /* torn */
    cellGcm_rsx_process_fifo();
    check(vm_read32(ctx + 8) == b && s_fifo_getoff == put, "a half-switched context is left alone");
    gw32(ctx, b); gw32(ctx + 4, b + 0x1000u - 8);                   /* the switch is done */
    cellGcm_rsx_process_fifo();
    check(vm_read32(ctx + 8) == b && s_fifo_getoff == put, "so is the next block");

    gw32(ctx, a); gw32(ctx + 4, b - 8); gw32(ctx + 8, b + 0x40);    /* and stays */
    cellGcm_rsx_process_fifo();
    cellGcm_rsx_process_fifo();
    check(vm_read32(ctx + 8) == a && vm_read32(ctrl) == SEG_B && s_fifo_getoff == SEG_B,
          "a real overrun is recycled one pass later");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const uint32_t vm_size = ppu_hle_inject_base + 0x10000u;
    vm_base = (uint8_t*)calloc(1, vm_size);
    if (!vm_base) { puts("FAIL: guest VM alloc"); return 1; }
    ppu_vm_size = vm_size;

    u32 ctx_out = host_alloc(4, 4);
    (void)cellGcmSetupContext(ctx_out, CMD_SIZE, IO_SIZE, IO_ADDR, host_alloc, host_w32);
    const uint32_t ctrl = (uint32_t)(uintptr_t)cellGcmGetControlRegister();

    /* A: probe 0, JUMP to B.  B: probe 1, probe 2, then a park at put. */
    u32 a = put_probe(0, 0);
    gw32(IO_ADDR + a, 0x20000000u | SEG_B);
    u32 b = put_probe(SEG_B, 1);
    b = put_probe(b, 2);
    gw32(IO_ADDR + b, 0x20000000u | b);          /* park: JUMP to itself */

    s_fifo_getoff = 0;
    vm_write32(ctrl + 4, 0);
    vm_write32(ctrl + 0, b);                     /* put at the park */
    cellGcm_rsx_process_fifo();

    check(seen_n == 3, "the three probe methods ran");
    check(seen_get[0] == 0, "in A, get is where the pass started");
    check(seen_get[1] == SEG_B, "in B, get is already B's start (the JUMP's target)");
    check(seen_get[2] == SEG_B, "get does not move with every method");
    check(vm_read32(ctrl + 4) == b, "after the pass, get is put");

    check_recycle(ctrl, 0); /* publishing PUT=0 immediately would hide the tail */
    check_recycle(ctrl, 8); /* the first command was already consumed */
    check_overrun(ctx_out, ctrl);

    printf("[gcm_get_on_jump] %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    free(vm_base);
    return fails ? 1 : 0;
}
