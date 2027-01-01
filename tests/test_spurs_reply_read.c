/* Use the real runner with the stack test's synthetic descriptor and stubs. */
#define main spurs_stack_test_main
#include "../runtime/spu/tests/test_spurs_job_stack.c"
#undef main
#include <assert.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#ifdef _MSC_VER
#define REPLY_TLS __declspec(thread)
#else
#define REPLY_TLS __thread
#endif
extern REPLY_TLS uint32_t g_spurs_job_cmd, g_spurs_job_mbox, g_spurs_job_mbox_intr;
extern REPLY_TLS int g_spurs_job_mbox_valid;

static uint32_t reply, intr;
static int post_zero;
static void post_reply(spu_context* ctx)
{
    if (reply || post_zero) spu_channel_write(&ctx->ch_out_mbox, reply);
    if (intr) spu_channel_write(&ctx->ch_out_intr_mbox, intr);
}

static void run(uint32_t block, uint32_t out, uint32_t interrupt, uint32_t expected)
{
    put32(JOB_EA + 0x4c, block);
    reply = out;
    intr = interrupt;
    /* No queue is attached, so an event (the interrupt mailbox) is lost: 1. */
    assert(spu_run_spurs_job(post_reply, 19, JOB_EA, 256) == (interrupt != 0));
    assert(g_spurs_job_mbox == out && g_spurs_job_mbox_intr == interrupt);
    assert(!!g_spurs_job_mbox_valid == !!(out || interrupt));
    assert(g_spurs_job_cmd == expected);
}

int main(void)
{
    build_job(0, 0);
    const uint32_t block = 0x40000;
    put32(block, 0x0105abcd);
    run(block, 7, 0, 0x105);
    run(block, 0, 0, 0); /* retire the previous classification */
    put32(block, 0x0106abcd);
    run(block, 0, 3, 0x106);
    run(0, 3, 0, 0);
    put32(block, 0x0111abcd);
    run(block, 8, 1, 0x111);

    /* No reply: user data at +0x4c need not point to a readable command. */
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    size_t size = info.dwPageSize;
#else
    long bytes = sysconf(_SC_PAGESIZE);
    assert(bytes > 0);
    size_t size = (size_t)bytes;
#endif
    assert(size && size <= sizeof(g_guest_mem) / 4);
    uintptr_t addr = (uintptr_t)(g_guest_mem + sizeof(g_guest_mem) / 2);
    addr += (size - addr % size) % size;
    uint32_t ea = (uint32_t)(addr - (uintptr_t)g_guest_mem);
#ifdef _WIN32
    DWORD previous, ignored;
    assert(VirtualProtect((void*)addr, size, PAGE_NOACCESS, &previous));
#else
    assert(mprotect((void*)addr, size, PROT_NONE) == 0);
#endif
    run(ea, 0, 0, 0);
    post_zero = 1;
    run(ea, 0, 0, 0);
#ifdef _WIN32
    assert(VirtualProtect((void*)addr, size, previous, &ignored));
#else
    assert(mprotect((void*)addr, size, PROT_READ | PROT_WRITE) == 0);
#endif
    puts("PASS: no reply, zero reply, protected page, query, interrupt and ordinary mailboxes");
    return 0;
}
