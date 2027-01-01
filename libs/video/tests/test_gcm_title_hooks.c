/* What a title's own host code can ask of the FIFO walker (cellGcmSys.c):
 * keep waiting on a park its SPU jobs will still fill, say where in the command
 * stream the walker is, stop at each flip until the host has shown it, wait in
 * place for one semaphore, and hold a main -> local copy back while a job
 * still writes its source. Every wait is bounded.
 *
 * Built and run by tools/test_gcm_title_hooks.py. */
#define main park_reuse_main
#include "test_gcm_park_reuse.c"                  /* its stubs and helpers */
#undef main
#include <pthread.h>

void rsx_live_draw_set_present_interval(int n) { (void)n; }

static int hold_on, busy_n;
static int hold(u32 park, u32 put) { (void)park; (void)put; return hold_on; }
static int busy(u32 ea, u32 bytes) { (void)ea; (void)bytes; return busy_n-- > 0; }

static u32 put_word(u32 io, u32 w) { gw32(IO_ADDR + io, w); return io + 4; }
static u32 put_acquire(u32 io, u32 off, u32 value)
{
    io = put_word(put_word(io, (1u << 18) | 0x64u), off);
    return put_word(put_word(io, (1u << 18) | 0x68u), value);
}
static void* write_label(void* v)
{
    usleep(40000);
    vm_write32(GCM_LABEL_GUEST_BASE + 0x420u, (u32)(uintptr_t)v);
    return NULL;
}
static uint32_t s_ctrl;
static unsigned long long run_to(u32 put)          /* one pass; how long it took */
{
    vm_write32(s_ctrl + 0, put);
    const unsigned long long t0 = ps3_ms_now();
    cellGcm_rsx_process_fifo();
    return ps3_ms_now() - t0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setenv("GCM_PARK_HOLD_MAX_MS", "500", 1);
    setenv("GCM_SEMA_ACQUIRE", "2", 1);
    setenv("GCM_SEMA_ACQUIRE_OFFS", "420", 1);
    setenv("GCM_SEMA_ACQUIRE_MS", "300", 1);
    setenv("GCM_BLIT_WAIT_MS", "200", 1);
    const uint32_t vm_size = ppu_hle_inject_base + 0x10000u;
    vm_base = (uint8_t*)calloc(1, vm_size);
    if (!vm_base) { puts("FAIL: guest VM alloc"); return 1; }
    ppu_vm_size = vm_size;
    (void)cellGcmSetupContext(host_alloc(4, 4), CMD_SIZE, IO_SIZE, IO_ADDR, host_alloc, host_w32);
    s_ctrl = (uint32_t)(uintptr_t)cellGcmGetControlRegister();
    const unsigned grace_us = (unsigned)GCM_PARK_GRACE_MS * 3u * 1000u;

    /* A park that was the write head: past the short grace the walker gives up
     * on it, unless the title says a job can still fill it. */
    u32 park = put_probe(0, 0), end = put_probe(SEG_B, 1);
    put_word(park, 0x20000000u | park);
    s_fifo_getoff = 0;
    run_to(park);
    g_gcm_park_hold_hook = hold; hold_on = 1;
    run_to(end); usleep(grace_us); run_to(end);
    check(s_fifo_getoff == park, "a park the title still wants is waited on past the grace");
    put_word(park, 0x20000000u | SEG_B);
    run_to(end);
    check(seen_n == 2 && s_fifo_getoff == end, "...and followed once it is filled");

    park = put_probe(SEG_C, 2); put_word(park, 0x20000000u | park);
    put_word(end, 0x20000000u | SEG_C);
    run_to(park);
    const unsigned long long t0 = ps3_ms_now();
    u32 past = put_probe(SEG_C + 0x100u, 3);
    while (s_fifo_getoff == park && ps3_ms_now() - t0 < 3000) { run_to(past); usleep(5000); }
    const unsigned long long held = ps3_ms_now() - t0;
    check(s_fifo_getoff == past && held >= 480 && held < 2500, "a park nobody fills is given up in the end");
    hold_on = 0;

    /* Inside a CALL the title's own position is the one after it. */
    u32 io = past;
    const u32 list = SEG_C + 0x800u;
    const u32 hole = put_probe(list, 4);
    put_word(hole, 0x20000000u | hole);
    const u32 after = put_word(io, list | 2u);
    io = put_probe(after, 5);
    run_to(io);
    check(s_fifo_getoff == hole && cellGcm_fifo_walker_offset() == after, "in a called list, the offset it returns to");
    put_word(hole, 0x00020000u);                   /* RET */
    run_to(io);
    check(s_fifo_getoff == io && cellGcm_fifo_walker_offset() == io, "outside one, the walker's own offset");

    /* Present at each flip: nothing behind the flip runs before the host has
     * taken it, and a host that does not come costs 250 ms. */
    cellGcm_set_present_each_flip(1);
    s_display_buffer_set[1] = 1;
    u32 n = seen_n;
    u32 flip = put_word(io, GCM_FLIP_MARKER | 1u);
    io = put_probe(flip, 6);
    run_to(io); run_to(io);
    check(s_fifo_getoff == flip && seen_n == n, "the walker stops at the flip and stays there");
    check(cellGcm_take_flip_pending_each() == 1, "the host takes the flip");
    run_to(io);
    check(s_fifo_getoff == io && seen_n == n + 1, "...and the walker goes on");
    check(cellGcm_take_flip_pending_each() == 0, "one flip is shown once");
    flip = put_word(io, GCM_FLIP_MARKER | 1u);
    io = put_probe(flip, 7);
    run_to(io); usleep((GCM_FLIP_HOLD_MAX_MS + 50u) * 1000u); run_to(io);
    check(s_fifo_getoff == io, "a host that does not come does not stop the walker for good");
    cellGcm_set_present_each_flip(0);

    /* GCM_SEMA_ACQUIRE=2 at the one offset named. */
    pthread_t th;
    n = seen_n;
    io = put_probe(put_acquire(io, 0x420u, 7u), 8);
    pthread_create(&th, NULL, write_label, (void*)(uintptr_t)7u);
    unsigned long long ms = run_to(io);
    pthread_join(th, NULL);
    check(s_fifo_getoff == io && seen_n == n + 1 && ms >= 25 && ms < 290, "the listed semaphore is waited for within the pass");
    io = put_probe(put_acquire(io, 0x430u, 9u), 9);
    ms = run_to(io);
    check(s_fifo_getoff == io && ms < 100, "one that is not listed is not");
    io = put_probe(put_acquire(io, 0x420u, 8u), 10);
    ms = run_to(io);
    check(s_fifo_getoff == io && ms >= 290 && ms < 2500, "a label nobody writes ends at GCM_SEMA_ACQUIRE_MS");

    /* The copy waits for the jobs that write its source, and not for ever. */
    g_gcm_blit_wait_hook = busy; busy_n = 50;
    nv3089_wait_jobs(0x1000u, 64u);
    check(busy_n == -1, "a copy waits until no job writes its source");
    busy_n = 0x7FFFFFFF;
    const unsigned long long t1 = ps3_ms_now();
    nv3089_wait_jobs(0x1000u, 64u);
    ms = ps3_ms_now() - t1;
    check(ms >= 190 && ms < 2500, "...for at most GCM_BLIT_WAIT_MS");

    printf("[gcm_title_hooks] %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    free(vm_base);
    return fails ? 1 : 0;
}
