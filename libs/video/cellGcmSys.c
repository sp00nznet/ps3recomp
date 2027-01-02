/*
 * ps3recomp - cellGcmSys HLE module implementation
 *
 * Manages RSX initialization, display buffer registration, flip control,
 * command buffer control, tile/zcull configuration, IO memory mapping,
 * report/label areas, and address-to-offset translation.
 *
 * Actual rendering is handled elsewhere -- this module just tracks state.
 */

#include "rsx_live_draw.h"
#include "rsx_draw_engine.h"
#include "rsx_subchannel.h"
#include "rsx_tiling.h"
#include "gcm_report_clock.h"
#include "ps3emu/ps3_env_once.h"
#include "cellGcmSys.h"
#include "../../runtime/platform/win32_compat.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write32 (translate + byte-swap, OOB-safe) */
#include "../../runtime/memory/vm.h"    /* VM_HLE_INJECT_BASE */
#include "../../runtime/spu/spu_coherency.h" /* the blit row copy's reservation bookkeeping */
#include "rsx_commands.h"                    /* rsx_state, rsx_process_command_buffer */
#include "../../include/ps3emu/guest_call.h" /* g_ps3_guest_caller for direct handler dispatch */
#include "../../include/ps3emu/guest_host_thread.h" /* the GCM interrupt thread's host stack */
#include "../../include/ps3emu/ps3_ftrace.h"  /* PS3_FTRACE timeline */
#include "../../include/ps3emu/ps3_trace.h"   /* PS3RECOMP_TRACE timeline */

/* Guest EA of the GCM context (begin/end/current/callback) the title writes its
 * command stream into; recorded by cellGcmSetupContext, drained by the RSX. */
static u32 s_gcm_context_ea = 0;
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "ps3emu/log_first.h"
#include "../../runtime/ps3_log.h"   /* ps3_log_verbose: the per-call tile/zcull lines */

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

/* ---------------------------------------------------------------------------
 * Timestamp helpers (same pattern as sys_timer)
 * -----------------------------------------------------------------------*/

#ifdef _WIN32
static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_init = 0;

static void ensure_qpc_init(void)
{
    if (!s_qpc_init) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_init = 1;
    }
}

static u64 get_timestamp_ns(void)
{
    LARGE_INTEGER now;
    ensure_qpc_init();
    QueryPerformanceCounter(&now);
    /* Convert to nanoseconds: (count * 1e9) / freq */
    return (u64)((double)now.QuadPart * 1000000000.0 / (double)s_qpc_freq.QuadPart);
}
#else
static u64 get_timestamp_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
}
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int  s_gcm_initialized = 0;
static u32  s_flip_mode   = CELL_GCM_DISPLAY_VSYNC;
static u32  s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
/* Flip requests (each puts the status back to WAITING) and the request a
 * pending flip completion was marked for: a completion delivered late must not
 * mark DONE a flip requested after it (see ppu_gcm_pump). */
static volatile u32 s_flip_req_seq, s_flip_tick_seq;
/* The status's read-modify-write transitions (request, tick, completion) run
 * on different threads; without a lock a completion could read "no newer
 * request" just before a request stored WAITING and then overwrite it. */
#ifdef _WIN32
static volatile LONG s_flip_lock;
#define FLIP_LOCK()   do { while (InterlockedCompareExchange(&s_flip_lock, 1, 0)) YieldProcessor(); } while (0)
#define FLIP_UNLOCK() InterlockedExchange(&s_flip_lock, 0)
#else
static volatile int s_flip_lock;
#define FLIP_LOCK()   do { while (__atomic_exchange_n(&s_flip_lock, 1, __ATOMIC_ACQUIRE)) {} } while (0)
#define FLIP_UNLOCK() __atomic_store_n(&s_flip_lock, 0, __ATOMIC_RELEASE)
#endif

/* Count of guest flip requests (SetFlipCommand / SetPrepareFlip). The present
 * loop uses this as the frame boundary: presenting only when a flip arrived
 * keeps partially-drained frames off screen (the ticker otherwise presents on
 * a fixed 16ms clock, and a drain that catches the guest mid-frame -- e.g.
 * while it's blocked in the FIFO-wrap recycle callback -- would show a
 * clear+few-draws frame as a visible flicker). */
static volatile u32 s_flip_request_count = 0;

u32 cellGcm_flip_request_count(void)
{
    return s_flip_request_count;
}
static u32  s_debug_level = CELL_GCM_DEBUG_LEVEL0;

/* Display buffers */
static CellGcmDisplayInfo s_display_buffers[CELL_GCM_MAX_DISPLAY_BUFFER_NUM];
static int s_display_buffer_set[CELL_GCM_MAX_DISPLAY_BUFFER_NUM];
static u32 s_current_display_buffer_id = 0;
/* Set by the flip (guest thread, at a get==put frame boundary); consumed by
 * the ticker, which presents the accumulated batch BEFORE draining further --
 * presenting on a raw flip-count change raced the drain and showed empty or
 * mixed batches (wave: black flashes, layout flicker). */
static volatile int s_flip_pending = 0;
/* A flip _cellGcmSetFlipCommand queued in the FIFO: | bufferId, bit 8 = ours. */
#define GCM_FLIP_MARKER 0xFEAD0100u
/* Flips queued into the command stream by gcm_flip_into_fifo, and how many of
 * those markers the drain has reached. The RSX completes a flip when it
 * executes it; until the drain reaches the marker, the flip has not happened,
 * however many vblanks go by. */
static volatile u32 s_fifo_flips_queued = 0, s_fifo_flips_reached = 0;
static u32 s_fifo_flips_completed = 0;   /* reached count at the last completion */
/* A flip requested outside the command stream (cellGcmSetFlipCommand, or a
 * 0xFEAD word the drain met), not completed yet. */
static volatile int s_flip_direct_pending = 0;

/* May this beat complete a flip? Yes if the drain has executed a flip marker
 * since the last completion, or if a flip that never went through the stream
 * is waiting. A flip that is queued, or written but not yet flushed, does not
 * hold back the completion of one already executed: the RSX reports the flip
 * it did, not the ones still ahead of it. With no flip outstanding there is
 * nothing to complete: Twisted Metal resets the flip status, takes about a
 * second to build its next frame here, then queues the flip, and a beat in
 * between that reported a flip made it take the new one for done. It then
 * rebuilt the command segment the walker was still waiting in. */
static int gcm_flip_executed_take(void)
{
    const u32 r = s_fifo_flips_reached;
    if (r != s_fifo_flips_completed) { s_fifo_flips_completed = r; return 1; }
    if (s_flip_direct_pending) { s_flip_direct_pending = 0; return 1; }
    return 0;
}
static int s_flip_pacing = -1;              /* PS3RECOMP_GCM_FLIP_PACING: -1 unread, 0 fixed, 1 adaptive */
static void gcm_flip_adaptive_poll(void);   /* below */
/* ponytail: fixed headroom, far above one frame's commands (Simpsons ~10 KB);
 * derive it from the observed per-frame volume if a title outgrows it. */
#define GCM_FLIP_WRAP_BYTES 0x40000u

int cellGcm_take_flip_pending(void)
{
    int v = s_flip_pending;
    s_flip_pending = 0;
    return v;
}

/* The flip now names this buffer. The shared draw engine presents on the
 * host's call and only learns a buffer from 0xE944 by itself, so it would
 * keep presenting display buffer 0 for a title that flips through 0xFEAD. */
static void gcm_set_current_display_buffer(u32 bufferId)
{
    s_current_display_buffer_id = bufferId;
    if (rsx_draw_engine_enabled())
        rsx_draw_engine_note_flip(bufferId);
}


/* The two JUMP encodings of the RSX FIFO: the old 0x20000000 | offset, and the new offset | 1 (the low two bits are 01
 * and the top three are 000, so the offset is the whole word with those bits cleared). Returns 1 and the target for
 * either. A new-style word read as a method header would be a count-0 header, and the walker would run on into the
 * data after the jump. */
static inline int gcm_fifo_jump_target(u32 w, u32* tgt)
{
    if ((w >> 29) == 1u)                  { *tgt = w & 0x1FFFFFFCu; return 1; }
    if ((w & 0xE0000003u) == 1u)          { *tgt = w & 0xFFFFFFFCu; return 1; }
    return 0;
}

/* The RSX puts its 3D state back to the reset values at a flip, and a title
 * may count on that: one sets ZSTENCIL_CLEAR_VALUE to 0 for a single clear
 * and never writes it again, so its later depth clears are to the far plane
 * only because every flip restored 0xFFFFFF00 (RPCS3's flip_command resets
 * the whole register file, rsx_state::reset). Here it reaches every consumer
 * of the method stream, at the flip's place in it.
 * TODO: the rest of the reset image; this is the one register a title has
 * been seen to depend on. */
static void gcm_fifo_flip_resets_state(rsx_state* state)
{
    const u32 m = NV4097_SET_ZSTENCIL_CLEAR_VALUE, v = RSX_DSP_ZSTENCIL_CLEAR_RESET;
    rsx_process_method(state, m, v);
    if (rsx_live_draw_enabled())   rsx_live_draw_method(m, v);
    if (rsx_draw_engine_enabled()) rsx_draw_engine_method(m, v);
}

/* Configuration */
static CellGcmConfig s_config;
/* Offset pages (1MB) known to be LOCAL-memory-derived (set by
 * cellGcmAddressToOffset when the guest converts a localAddress-range EA). */
static u8 s_local_offset_page[1024];

/* Command buffer control */
static CellGcmControl s_control;

/* Offset table storage
 *
 * set_offset_table/clear_offset_table keep these two host arrays in step with
 * the IO mappings, and that part was always fine. What was not: the tables
 * cellGcmGetOffsetTable hands out are indexed BY THE GUEST --
 * ioAddress[ea >> 20] and eaAddress[io >> 20] -- and it handed over 64-bit host
 * pointers through a struct whose guest form is two 4-byte fields, so the title
 * got two truncated addresses pointing at nothing it could read.
 *
 * The guest-visible copy lives in the reserved GCM window alongside the label
 * and control blocks, published on each call. 4096 pages covers the 4 GiB
 * address space at 1 MiB granularity, 8 KiB a side, and this is not a hot path.
 * 0xFFFF means "not mapped", as it does in the host tables. */
/* Default home for the HLE-visible GCM window; a port overrides it before
 * running guest code when its title claims this address range. */
uint32_t ppu_hle_inject_base = 0x20000000u;

static u16 s_io_address_table[65536];
static u16 s_ea_address_table[65536];

#define GCM_OFFSET_TABLE_PAGES   4096u                 /* 4 GiB / 1 MiB       */
#define GCM_OFFSET_TABLE_IO_ADDR (VM_HLE_INJECT_BASE + 0x3000u)           /* ea >> 20  -> io>>20 */
#define GCM_OFFSET_TABLE_EA_ADDR (VM_HLE_INJECT_BASE + 0x5000u)           /* io >> 20  -> ea>>20 */

/* Local memory bump allocator */
static u32 s_local_mem_allocated = 0;  /* next free offset in local memory */

/* IO memory mapping table */
typedef struct IoMapping {
    u32 ea;         /* effective address in main memory */
    u32 io;         /* IO offset (RSX-visible) */
    u32 size;       /* size of mapping */
    int active;     /* 1 if this slot is in use */
} IoMapping;

static IoMapping s_io_mappings[CELL_GCM_MAX_IO_MAPPINGS];
static int s_io_mapping_count = 0;
/* One past the highest slot ever handed out since the table was last cleared:
 * every active slot is below it. Slots are taken first-free, so it stays at
 * the peak number of simultaneous mappings. Lets gcm_ea2io_range(), which runs
 * on every SPU PUT, skip the never-used tail of the table. It only grows
 * between resets, so a reader racing a map or unmap elsewhere in the table
 * still reaches every mapping that stays active. */
static int s_io_mapping_hw = 0;

/* Callback handlers — these are GUEST OPD addresses passed by the
 * recompiled game, not host function pointers. Stored as uint32_t and
 * invoked through g_ps3_guest_caller (see ps3emu/guest_call.h). */

/* Handler mask exported for the RSX event delivery path. Bit layout matches
 * the RPCS3 SYS_RSX_EVENT enum (vblank=0x02, flip=0x04, user_cmd=0x80).
 * The runner's vblank tick reads this to decide which events to send to
 * the libgcm interrupt thread. Updated by Set*Handler below.
 *
 * If g_gcm_driver_info_ea is non-zero, the mask is also written to
 * driver_info + 0x12C0 so the game's own libgcm interrupt path can read it
 * directly from guest memory. The runner sets g_gcm_driver_info_ea during
 * RSX context allocation. */
uint32_t g_gcm_handler_mask = 0;
uint32_t g_gcm_driver_info_ea = 0;

static u32 s_flip_handler_opd     = 0;

/* GCM_FLIPCB_ONTICK=1: fire the guest flip handler only when the flip
 * completes (cellGcmTickFlip), not also when it is requested. */
static int gcm_flipcb_on_tick_only(void)
{
    static int v = -1;
    if (v < 0) v = getenv("GCM_FLIPCB_ONTICK") ? 1 : 0;
    return v;
}

static u32 s_vblank_handler_opd   = 0;
static u32 s_user_handler_opd     = 0;
static u32 s_second_v_handler_opd = 0;
/* YDKJ_HANDLERFIX: the handler OPD's code word (*(opd)) gets clobbered to 0 by a
 * mislifted store, so g_ps3_guest_caller reads code=0 -> "not registered" and the
 * game's per-flip/vblank callback never fires -> render/advance loop stalls. We
 * capture the code at Set*Handler time (OPD still valid) and restore the OPD word
 * before each invocation if it's been clobbered. */
extern u32 vm_read32(unsigned int);
static u32 s_flip_handler_code    = 0;
static u32 s_vblank_handler_code  = 0;
static void ydkj_restore_handler_opd(u32 opd, u32 code) {
    static int fix = -1; if (fix < 0) fix = getenv("YDKJ_HANDLERFIX") ? 1 : 0;
    if (!fix || !opd || !code) return;
    extern u8* vm_base; if (!vm_base) return;
    if (vm_read32(opd) == 0) {
        u8* p = vm_base + opd; p[0]=(u8)(code>>24); p[1]=(u8)(code>>16); p[2]=(u8)(code>>8); p[3]=(u8)code;
        static int _n=0; if(PS3_LOG_FIRST(_n, 6)) fprintf(stderr,"[HANDLERFIX] restored clobbered OPD 0x%08X code=0x%08X\n",opd,code);
    }
}
static void gcm_update_handler_mask(void)
{
    uint32_t m = 0;
    if (s_vblank_handler_opd) m |= 0x02;
    if (s_flip_handler_opd)   m |= 0x04;
    if (s_user_handler_opd)   m |= 0x80;
    g_gcm_handler_mask = m;
    if (g_gcm_driver_info_ea)
        vm_write32(g_gcm_driver_info_ea + 0x12C0, m);
}

/* Legacy host-typed slots kept around for any caller still treating
 * these as host pointers. New code should use the _opd slots. */
static CellGcmFlipHandler    s_flip_handler    = NULL;
static CellGcmVBlankHandler  s_vblank_handler  = NULL;
static CellGcmUserHandler    s_user_handler    = NULL;
static CellGcmSecondVHandler s_second_v_handler = NULL;

/* Flip timing */
/* Guest system time (us, sys_time_get_system_time's clock) of the last flip:
 * titles pace frames as period - (system time - this). */
static u64 s_last_flip_time = 0;   /* set where a flip completes */
uint64_t ps3_system_time_us(void);   /* runtime/syscalls/sys_timer.c */

/* VBlank counter (incremented on each flip as approximation) */
static u32 s_vblank_count = 0;

/* IO map reservation tracking */
static u32 s_io_map_reserved = 0;  /* bytes reserved for IO mapping */

/* Default FIFO mode */
static s32 s_default_fifo_mode = 0;

/* Graphics / queue handlers */
static CellGcmGraphicsHandler s_graphics_handler = NULL;
static CellGcmQueueHandler    s_queue_handler    = NULL;

/* Second V / VBlank frequency */
static u32 s_second_v_frequency = 0;
static u32 s_vblank_frequency   = 0;

/* User command */
#ifdef _WIN32
static volatile LONG s_user_command = 0;
#define GCM_USER_STORE(cmd) InterlockedExchange(&s_user_command, (LONG)(cmd))
/* Pair the pending marker with its cause so a later producer cannot
 * overwrite a cause already claimed by the callback pump. */
static volatile LONG64 s_user_pending = 0;
#define GCM_USER_PENDING_STORE(value) InterlockedExchange64(&s_user_pending, (LONG64)(value))
#define GCM_USER_PENDING_TAKE() ((u64)InterlockedExchange64(&s_user_pending, 0))
#else
#include <stdatomic.h>
static atomic_uint s_user_command = 0;
#define GCM_USER_STORE(cmd) atomic_store(&s_user_command, (cmd))
static _Atomic(u64) s_user_pending = 0;
#define GCM_USER_PENDING_STORE(value) atomic_store(&s_user_pending, (value))
#define GCM_USER_PENDING_TAKE() atomic_exchange(&s_user_pending, 0)
#endif

/* Tile configuration (up to 15 tiles, 8 commonly used) */
static CellGcmTileInfo s_tiles[CELL_GCM_MAX_TILE_COUNT];

/* Every RSX client reads and writes tiled main memory through the tiling
 * (rsx_tiling.h): publish what is bound. */
static void gcm_tile_publish(u32 index)
{
    const CellGcmTileInfo* t = &s_tiles[index];
    if (t->bound) rsx_tiling_set(index, t->tile & 1u, t->offset, t->size, t->pitch, t->bank);
    else          rsx_tiling_set(index, 0, 0, 0, 0, 0);
}

static void gcm_tiles_publish(void)
{
    for (u32 i = 0; i < CELL_GCM_MAX_TILE_COUNT; i++) gcm_tile_publish(i);
}

/* Zcull configuration (8 zcull regions) */
static CellGcmZcullInfo s_zcull[CELL_GCM_MAX_ZCULL_COUNT];

/* Report data area (256 slots, each 16 bytes) */
static CellGcmReportData s_report_data[CELL_GCM_MAX_REPORT_COUNT];

/* NV4097_SET_CONTEXT_DMA_REPORT (0x1A8): where NV4097_GET_REPORT writes.
 * Local (0xFEED0000, the default): the s_report_data slots above, read back
 * through cellGcmGetReport* / cellGcmGetReportDataAddress. Main memory
 * (0xFEED0001, or CELL_GCM_CONTEXT_DMA_REPORT_LOCATION_MAIN 0xBAD68000): the
 * report's 24-bit offset is an IO offset, and the 16-byte report goes to
 * guest memory at gcm_io2ea(offset), where the title reads it itself.
 * Killzone 3 sets 0xFEED0001 and keeps its reports in its own frame data. */
static u32 s_report_dma = 0xFEED0000u;

/* GET_REPORT timestamp in nanoseconds, strictly rising (gcm_report_clock.h).
 * PS3RECOMP_GCM_REPORT_BUSY_SCALE=<0..1>: the share of the walker's drain
 * time the stamps count, 1 by default; 0 leaves the RSX's own work out, for a
 * title that scales its detail by GPU frame time measured with reports. Only
 * the walker reaches these, under s_gcm_fifo_lock. */
static gcm_report_clock s_report_clock;
static int s_report_clock_ready;

static gcm_report_clock* gcm_report_clock_get(void)
{
    if (!s_report_clock_ready) {
        const char* e = ps3_env_once("PS3RECOMP_GCM_REPORT_BUSY_SCALE");
        gcm_report_clock_init(&s_report_clock, gcm_report_clock_parse_scale(e));
        s_report_clock_ready = 1;
    }
    return &s_report_clock;
}

static u64 gcm_report_timestamp(void)
{
    return gcm_report_clock_stamp(gcm_report_clock_get(), get_timestamp_ns());
}

/* Label area (256 labels, each u32). Labels live in GUEST memory so the
 * recompiled game can poll them via vm_read32; cellGcmGetLabelAddress returns a
 * guest address into this window (16-byte spaced as on hardware). A host array
 * pointer would be read as a guest offset and land out of bounds. */
#define GCM_LABEL_GUEST_BASE  (VM_HLE_INJECT_BASE + 0x0000u)
#define GCM_LABEL_STRIDE      0x10u
static u32 s_labels[CELL_GCM_MAX_LABEL_COUNT];

/* GCM control register (put/get/ref). This MUST live in guest memory: the title
 * takes the pointer from cellGcmGetControlRegister, writes `put` when it kicks
 * the FIFO, and spins reading `get`/`ref` to know the RSX has caught up. A host
 * pointer would be read through vm_base as a guest address and never update, so
 * every FIFO-space / cellGcmFinish wait would hang. Placed just past the 256
 * label slots (0x03000000..0x03001000). Fields are big-endian (vm_write32). */
#define GCM_CONTROL_GUEST_ADDR (VM_HLE_INJECT_BASE + 0x2000u)

/* Synthetic guest code EA for the FIFO command-buffer-full callback. The title's
 * inline gcmReserve calls context->callback(context, count) when `current` nears
 * `end`; we point the context's callback OPD at this EA and register it in the
 * PPU function table (ppu_sysprx.cpp: hle_gcm_callback) so the indirect call
 * routes back into cellGcm_fifo_recycle(). Lives in the injected control page,
 * never real guest code. MUST match GCM_FIFO_CALLBACK_SENTINEL_EA there. */
#define GCM_FIFO_CALLBACK_SENTINEL_EA (VM_HLE_INJECT_BASE + 0x2F00u)

/* EA the ticker's RSX drain has consumed up to. Exposed so the wrap callback can
 * wait for the RSX to catch up before recycling the ring (else the frame's
 * just-written commands are lost). Updated in cellGcm_rsx_process_fifo. */
volatile u32 g_gcm_fifo_drained_ea = 0;

/* The guest variable cellGcmInit's ctx_out pointed at -- the title's own
 * gCellGcmCurrentContext. A title that switches to a command buffer of its own
 * does it by repointing this, and until something reads it back the runtime has
 * no way to notice. GCM_CTXDBG=1 reports it. */
static u32 s_gcm_ctx_out_ea = 0;

/* Set by cellGcm_syscall_bringup: this run reaches RSX through the lv2 sys_rsx_*
 * syscalls (libs/video/sys_rsx.c) rather than through the HLE cellGcm* imports. */
static int s_gcm_syscall_mode = 0;

/* ---------------------------------------------------------------------------
 * Internal helpers
 * -----------------------------------------------------------------------*/

/* The guest's copy of the tables is the real thing once cellGcmGetOffsetTable
 * has handed it out: titles keep the pointers and convert addresses inline
 * (ioAddress[ea >> 20], 0xFFFF and up meaning unmapped) instead of calling
 * cellGcmAddressToOffset. Publishing only inside cellGcmGetOffsetTable left
 * every later map and unmap out of it. God of War: Ascension maps more main
 * memory after taking the table, converts a command buffer pointer in it to
 * `put`, gets -1, and the FIFO walker then runs off the end of its commands
 * into shader microcode. From the first hand-out on, each changed entry is
 * written through. */
static int s_offset_tables_published;
static void gcm_mirror_offset_entry(u32 ea_page, u32 io_page)
{
    if (!s_offset_tables_published) return;
    if (ea_page < GCM_OFFSET_TABLE_PAGES)
        vm_write16(GCM_OFFSET_TABLE_IO_ADDR + ea_page * 2, s_io_address_table[ea_page]);
    if (io_page < GCM_OFFSET_TABLE_PAGES)
        vm_write16(GCM_OFFSET_TABLE_EA_ADDR + io_page * 2, s_ea_address_table[io_page]);
}

/* Populate the offset table entries for an IO mapping */
static void populate_offset_table(u32 ea, u32 io, u32 size)
{
    /*
     * The offset table uses 1MB pages (20-bit shift).
     * ioAddress[ea >> 20] = io >> 20   (EA -> IO offset)
     * eaAddress[io >> 20] = ea >> 20   (IO offset -> EA)
     */
    /* Round UP: a mapping is described by whole 1MB table entries, so a size
     * that is not a multiple of 1MB still needs its final partial page mapped.
     * Truncating dropped that page -- and dropped the mapping ENTIRELY for any
     * size below 1MB (pages == 0) -- after which cellGcmResolveOffset finds no
     * IO entry and falls back to VRAM, where the guest never wrote anything. */
    u32 pages = (size + 0xFFFFFu) >> 20;  /* number of 1MB pages, rounded up */
    u32 ea_page = ea >> 20;
    u32 io_page = io >> 20;

    for (u32 i = 0; i < pages && (ea_page + i) < 65536 && (io_page + i) < 65536; i++) {
        s_io_address_table[ea_page + i] = (u16)(io_page + i);
        s_ea_address_table[io_page + i] = (u16)(ea_page + i);
        gcm_mirror_offset_entry(ea_page + i, io_page + i);
    }
}

/* Clear offset table entries for an IO mapping */
static void clear_offset_table(u32 ea, u32 io, u32 size)
{
    u32 pages = (size + 0xFFFFFu) >> 20;  /* rounded up, as populate_offset_table mapped them */
    u32 ea_page = ea >> 20;
    u32 io_page = io >> 20;

    for (u32 i = 0; i < pages && (ea_page + i) < 65536 && (io_page + i) < 65536; i++) {
        s_io_address_table[ea_page + i] = 0xFFFF;
        s_ea_address_table[io_page + i] = 0xFFFF;
        gcm_mirror_offset_entry(ea_page + i, io_page + i);
    }
}

/* Find an IO mapping by EA */
static IoMapping* find_mapping_by_ea(u32 ea)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active && s_io_mappings[i].ea == ea)
            return &s_io_mappings[i];
    }
    return NULL;
}

/* Find an IO mapping by IO offset */
static IoMapping* find_mapping_by_io(u32 io)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active && s_io_mappings[i].io == io)
            return &s_io_mappings[i];
    }
    return NULL;
}

/* Find a free IO mapping slot */
static IoMapping* find_free_mapping(void)
{
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (!s_io_mappings[i].active) {
            /* Raised before the caller activates the slot; a caller that then
             * fails leaves it one slot high, which only costs a visit. */
            if (i >= __atomic_load_n(&s_io_mapping_hw, __ATOMIC_RELAXED))
                __atomic_store_n(&s_io_mapping_hw, i + 1, __ATOMIC_RELAXED);
            return &s_io_mappings[i];
        }
    }
    return NULL;
}

/* Valid tiled pitch sizes (power-of-two aligned, common RSX values) */
static const u32 s_valid_pitches[] = {
    0x0200, 0x0300, 0x0400, 0x0500, 0x0600, 0x0700, 0x0800,
    0x0A00, 0x0C00, 0x0D00, 0x0E00, 0x1000, 0x1400, 0x1800,
    0x1A00, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3400, 0x3800,
    0x4000, 0x5000, 0x6000, 0x6800, 0x7000, 0x8000, 0xA000,
    0xC000, 0xD000, 0xE000, 0x10000
};
static const int s_valid_pitch_count = sizeof(s_valid_pitches) / sizeof(s_valid_pitches[0]);

/* ---------------------------------------------------------------------------
 * API implementations -- Initialization
 * -----------------------------------------------------------------------*/

/* NID: 0xB2E761D4 */
s32 cellGcmInit(u32 cmdSize, u32 ioSize, u32 ioAddress)
{
    printf("[cellGcmSys] Init(cmdSize=0x%X, ioSize=0x%X, ioAddr=0x%08X)\n",
           cmdSize, ioSize, ioAddress);

    if (s_gcm_initialized) {
        printf("[cellGcmSys] WARNING: already initialized\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    memset(s_display_buffers, 0, sizeof(s_display_buffers));
    memset(s_display_buffer_set, 0, sizeof(s_display_buffer_set));
    memset(&s_config, 0, sizeof(s_config));
    memset(&s_control, 0, sizeof(s_control));
    memset(s_io_mappings, 0, sizeof(s_io_mappings));
    __atomic_store_n(&s_io_mapping_hw, 0, __ATOMIC_RELAXED);
    memset(s_tiles, 0, sizeof(s_tiles));
    gcm_tiles_publish();
    memset(s_zcull, 0, sizeof(s_zcull));
    memset(s_report_data, 0, sizeof(s_report_data));
    s_report_dma = 0xFEED0000u;
    memset(s_labels, 0, sizeof(s_labels));
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));

    /*
     * Populate a plausible configuration.
     * In a real implementation these would reflect actual allocated memory.
     */
    s_config.localAddress    = 0xC0000000;  /* typical RSX local mem base */
    s_config.localSize       = 0x0F900000u;  /* 249 MB: retail PS3 value; 256 MB overflows 28-bit heap size field */
    s_config.ioAddress       = ioAddress;
    s_config.ioSize          = ioSize;
    s_config.memoryFrequency = 650000000;   /* 650 MHz */
    s_config.coreFrequency   = 500000000;   /* 500 MHz */

    s_local_mem_allocated = 0;
    s_io_mapping_count = 0;
    /* Unmapped = 0xFFFF. The tables are static (zero-initialized), so without
     * this every unmapped EA page silently aliased io page 0 (and vice versa),
     * producing plausible-but-wrong offsets instead of a translation failure. */
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));
    s_current_display_buffer_id = 0;
    s_flip_handler = NULL;
    s_vblank_handler = NULL;
    s_user_handler = NULL;
    s_second_v_handler = NULL;
    s_last_flip_time = ps3_system_time_us();
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_flip_mode = CELL_GCM_DISPLAY_VSYNC;
    s_debug_level = CELL_GCM_DEBUG_LEVEL0;
    s_vblank_count = 0;
    s_io_map_reserved = 0;
    s_default_fifo_mode = 0;
    s_graphics_handler = NULL;
    s_queue_handler = NULL;
    s_second_v_frequency = 0;
    s_vblank_frequency = 0;
    GCM_USER_STORE(0);
    GCM_USER_PENDING_STORE(0);

    /* Set up the initial IO mapping for the command buffer region */
    if (ioAddress != 0 && ioSize > 0) {
        populate_offset_table(ioAddress, 0, ioSize);

        s_io_mappings[0].ea     = ioAddress;
        s_io_mappings[0].io     = 0;
        s_io_mappings[0].size   = ioSize;
        __atomic_store_n(&s_io_mapping_hw, 1, __ATOMIC_RELAXED);
        s_io_mappings[0].active = 1;
        s_io_mapping_count = 1;
    }

    /* Zero the guest-visible control register (put/get/ref). */
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, 0);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, 0);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 8, 0);

    /* Watch SPU DMA for pushbuffers. A title that builds its command stream on
     * an SPU never tells libgcm where that stream is, so the write is the only
     * evidence of it -- see gcm_note_spu_put. Costs one NULL check per SPU DMA
     * for titles that do not. */
    { extern void (*g_spu_put_hook)(u32 ea, u32 size);
      void gcm_note_spu_put(u32 ea, u32 size);       /* defined with the walker */
      void gcm_forget_spu_blocks(void);
      gcm_forget_spu_blocks();
      g_spu_put_hook = gcm_note_spu_put; }

    s_gcm_initialized = 1;
    return CELL_OK;
}

/* GCM_FIFO_SEGMENT=<bytes>: hand the title its command ring a segment at a
 * time, as libgcm does (RPCS3's _cellGcmInitBody uses 32 KB). The context's
 * `end` is the end of the current segment, so the title's own reserve calls
 * the buffer-full callback at every segment; the callback publishes `put`
 * there and moves on (gcm_fifo_next_segment). The RSX then starts on a frame
 * while the title is still writing it. With the whole ring as one segment,
 * as before, `put` moves only when the title flushes: God of War HD flushes
 * twice a frame, the second time at its flip, so its ~1.2 MB of commands
 * reached the walker in one go and the title and the walker took turns.
 * Unset (the default), nothing changes. */
static u32 s_seg_size = 0, s_ring_begin = 0, s_ring_end = 0;

/* Reusable _cellGcmInitBody core (NID 0x15BAE46B). See cellGcmSys.h for why the
 * guest vm is injected as callbacks. The CellGcmContextData layout here is the
 * one proven in the shipping Simpsons port (begin@0/end@4/current@8/callback@C);
 * getting it wrong makes the game read `current` as the callback OPD and stall
 * in cellGcmFlush. The command buffer is the start of the game's IO region. */
u32 cellGcmSetupContext(u32 ctx_out_addr, u32 cmdSize, u32 ioSize, u32 ioAddress,
                        CellGcmGuestAlloc galloc, CellGcmGuestWrite32 gwrite32)
{
    if (cmdSize < 0x10000)
        cmdSize = 0x10000;

    /* PSL1GHT's gcmInitBody passes ioAddress = 0, expecting gcm to allocate the
     * IO region itself (the official SDK has the app allocate and pass it).
     * Taking the 0 literally put the FIFO command buffer at guest address 0 --
     * the guest then wrote its command stream over low memory and every offset
     * resolution failed. Allocate a guest region of ioSize instead. */
    if (ioAddress == 0 && galloc)
        ioAddress = galloc(ioSize ? ioSize : 0x100000, 0x100000);

    cellGcmInit(cmdSize, ioSize, ioAddress);

    u32 cmdbuf = ioAddress;                 /* FIFO lives at the IO region start */
    {
        const char* e = getenv("GCM_FIFO_SEGMENT");
        const u32 seg = e ? (u32)strtoul(e, NULL, 0) : 0;
        if (seg >= 0x1000 && (seg & 0xFFFu) == 0 && cmdSize >= 2 * seg) {
            s_seg_size = seg;
            s_ring_begin = cmdbuf;
            s_ring_end = cmdbuf + cmdSize - cmdSize % seg;
            printf("[cellGcmSys] command ring 0x%08X-0x%08X in %u KB segments%c",
                   s_ring_begin, s_ring_end, seg / 1024, 10);
        }
    }
    u32 cdata  = galloc ? galloc(16, 16) : 0;
    if (cdata && gwrite32) {
        gwrite32(cdata + 0x0, cmdbuf);              /* begin   */
        /* end: the wrap JUMP's slot, as in the SDK (#648); with GCM_FIFO_SEGMENT
         * (#566) the first segment less the 4 bytes its closing JUMP needs. */
        gwrite32(cdata + 0x4, s_seg_size ? cmdbuf + s_seg_size - 4 : cmdbuf + cmdSize - 4);
        gwrite32(cdata + 0x8, cmdbuf);              /* current */
        /* Command-buffer-full callback: a guest OPD {func, toc} routed to
         * hle_gcm_callback -> cellGcm_fifo_recycle. Without a real callback the
         * ring never recycles and the FIFO wedges once `current` reaches `end`. */
        u32 opd = galloc ? galloc(8, 8) : 0;
        if (opd) {
            gwrite32(opd + 0x0, GCM_FIFO_CALLBACK_SENTINEL_EA);  /* func EA */
            gwrite32(opd + 0x4, 0);                              /* toc (unused) */
            gwrite32(cdata + 0xC, opd);                          /* callback OPD */
        } else {
            gwrite32(cdata + 0xC, 0);
        }
        if (ctx_out_addr)
            gwrite32(ctx_out_addr, cdata);          /* *context = &ctxdata */
        s_gcm_ctx_out_ea = ctx_out_addr;   /* the title's gCellGcmCurrentContext */
        s_gcm_context_ea = cdata;                   /* RSX drains commands from here */
    }
    return cdata;
}

s32 cellGcmGetConfiguration(CellGcmConfig* config)
{
    /* `config` is a GUEST address; write the 6 u32 fields big-endian via
     * vm_write32 (a raw *config = s_config faults / is host-endian). The game
     * reads localAddress/localSize from here to lay out VRAM framebuffers. */
    uint32_t cfg = (uint32_t)(uintptr_t)config;
    if (!cfg)
        return CELL_GCM_ERROR_INVALID_VALUE;

    vm_write32(cfg +  0, s_config.localAddress);
    vm_write32(cfg +  4, s_config.ioAddress);
    vm_write32(cfg +  8, s_config.localSize);
    vm_write32(cfg + 12, s_config.ioSize);
    vm_write32(cfg + 16, s_config.memoryFrequency);
    vm_write32(cfg + 20, s_config.coreFrequency);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Command buffer control
 * -----------------------------------------------------------------------*/

/* NID: 0x8572A8E0 */
CellGcmControl* cellGcmGetControlRegister(void)
{
    /* Return the GUEST address of the control register (not &s_control, a host
     * pointer). The recompiled title reads/writes it through vm_base, so it must
     * be a guest EA for put/get/ref to actually flow. */
    return (CellGcmControl*)(uintptr_t)GCM_CONTROL_GUEST_ADDR;
}

/* ---------------------------------------------------------------------------
 * Display / flip
 * -----------------------------------------------------------------------*/

/* NID: 0xDB23E867 */
u32 cellGcmGetCurrentField(void)
{
    /* Returns 0 or 1 for interlaced; always 0 for progressive. */
    return 0;
}

/* NID: 0xA53D12AE */
void cellGcmSetFlipMode(u32 mode)
{
    printf("[cellGcmSys] SetFlipMode(mode=%u)\n", mode);
    s_flip_mode = mode;
}

/* NID: 0xC44D8F34 */
void cellGcmSetWaitFlip(void)
{
    /* Block until the pending flip completes (the present thread marks it done
     * via cellGcmTickFlip, ~once per display refresh). This throttles the title
     * to vsync; without it the guest loops unthrottled and many frames batch
     * into a single host present -> the console text stacks/duplicates. */
#ifdef _WIN32
    __declspec(dllimport) void __stdcall Sleep(unsigned long);
#endif  /* elsewhere: runtime/platform/win32_compat.h */
    const uint64_t tr_t0 = s_flip_status == CELL_GCM_FLIP_STATUS_WAITING ? ps3_trace_begin() : 0;
    for (int i = 0; i < 64 && s_flip_status == CELL_GCM_FLIP_STATUS_WAITING; i++) {
        if (s_flip_pacing != 0) gcm_flip_adaptive_poll();
        Sleep(1);
    }
    ps3_trace_end(tr_t0, PS3_TR_PPU_GCM_WAIT_FLIP, 0, 0);
    /* A flip still WAITING after the bound is left to the tick. Forcing DONE
     * here skipped its completion: the tick only completes WAITING flips, so
     * the flip handler never ran for it, and inFAMOUS 2, whose handler writes
     * the FIFO put it deferred, hung with get == put whenever a frame took
     * longer than the bound. */
}

/* NID: 0xDF6476BD. The same wait without libgcm's command-buffer space check;
 * this HLE writes no command, so it is the same call. GH3 makes it ~36 times
 * a boot and got a faked CELL_OK (no wait at all) before this was registered. */
void cellGcmSetWaitFlipUnsafe(void) { cellGcmSetWaitFlip(); }

/* NID: 0x51C9D62B */
void cellGcmResetFlipStatus(void)
{
    { static int n = 0;
      static int fd = -1; if (fd < 0) fd = getenv("FLIP_DBG") ? 1 : 0;
      if (fd && PS3_LOG_FIRST(n, 12))
          fprintf(stderr, "[FLIP] ResetFlipStatus%c", 10); }
    FLIP_LOCK();
    s_flip_status = CELL_GCM_FLIP_STATUS_WAITING;
    s_flip_req_seq++;
    FLIP_UNLOCK();
}

/* NID: 0xE315A0B2 */
u32 cellGcmGetFlipStatus(void)
{
    /* Avoid host-calling the guest OPDs directly (they're not valid host
     * function pointers). Use cellGcmTickVBlank() / TickFlip() instead,
     * which dispatch via g_ps3_guest_caller — see below. */
    /* Report the CURRENT status; cellGcmTickFlip (the ticker's 60Hz vblank
     * beat) completes pending flips. The old self-completing version made
     * every wait-for-flip loop exit on its first poll, so titles ran
     * completely unpaced (wave: 95 fps with a fixed-dt simulation). */
    { static int n = 0;
      static int fd = -1; if (fd < 0) fd = getenv("FLIP_DBG") ? 1 : 0;
      if (fd && PS3_LOG_FIRST(n, 24))
          fprintf(stderr, "[FLIP] GetFlipStatus -> %u (0=DONE 1=WAITING)%c",
                  s_flip_status, 10); }
    if (s_flip_pacing != 0) gcm_flip_adaptive_poll();
    /* PS3RECOMP_TRACE: a title that spins here is waiting for the flip. */
    const u32 st = s_flip_status;
    if (ps3_trace_on()) {
        if (st == CELL_GCM_FLIP_STATUS_WAITING) ps3_trace_poll(PS3_TR_PPU_GCM_FLIP_POLL, 0);
        else ps3_trace_poll_end(PS3_TR_PPU_GCM_FLIP_POLL);
    }
    return st;
}

/* Host-side ticks. The game's host driver (e.g. flow main.cpp) calls
 * these periodically so registered guest handlers fire — that's what
 * drives the title-screen state machine for many games. */
#include "ps3emu/guest_call.h"

/* ---------------------------------------------------------------------------
 * Serialized vblank/flip/user handler delivery.
 *
 * Tick producers publish pending work. The runner pumps it at HLE boundaries
 * or on a dedicated callback thread. The pump serializes guest handlers with
 * one another; it does not stop unrelated guest execution on other threads.
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
#include <windows.h>
static volatile LONG s_gcm_pending = 0;    /* bit0 = vblank, bit1 = flip */
/* Wakes one guest thread blocked in a semaphore wait, which then pumps (see
 * ppu_gcm_wait_pump). Auto-reset; NULL until the first such wait. */
static HANDLE s_gcm_pump_ev = NULL;
static void gcm_pump_wake(void) { if (s_gcm_pump_ev) SetEvent(s_gcm_pump_ev); }
#define GCM_PENDING_SET(bits)  (InterlockedOr(&s_gcm_pending, (bits)), gcm_pump_wake())
#define GCM_PENDING_TAKE()     InterlockedExchange(&s_gcm_pending, 0)
static volatile LONG s_gcm_pumping = 0;
#define GCM_PUMP_TRY_ENTER() (InterlockedCompareExchange(&s_gcm_pumping, 1, 0) == 0)
#define GCM_PUMP_LEAVE()     InterlockedExchange(&s_gcm_pumping, 0)
#else
#include <stdatomic.h>
static atomic_int s_gcm_pending = 0;
#define GCM_PENDING_SET(bits)  atomic_fetch_or(&s_gcm_pending, (bits))
#define GCM_PENDING_TAKE()     atomic_exchange(&s_gcm_pending, 0)
static atomic_flag s_gcm_pumping = ATOMIC_FLAG_INIT;
#define GCM_PUMP_TRY_ENTER() (!atomic_flag_test_and_set_explicit(&s_gcm_pumping, memory_order_acquire))
#define GCM_PUMP_LEAVE()     atomic_flag_clear_explicit(&s_gcm_pumping, memory_order_release)
#endif

/* PS3RECOMP_GCM_FLIP_PACING=adaptive (opt-in; unset keeps the fixed beat).
 *
 * By default a flip the drain has executed completes on the next 60 Hz beat
 * (cellGcm_request_tick / cellGcmTickFlip), so a frame that misses a beat
 * waits for the one after, and everything the title orders behind its flip
 * waits with it. Adaptive pacing completes an executed flip as soon as one
 * display period has passed since the previous completion: at
 * max(execution, last completion + 1/60 s). It still completes only flips
 * the drain has executed, through the same pending-completion and delivery
 * path as the beat (status, handler, and the late-delivery and newer-request
 * rules in ppu_gcm_pump), and never more than one per period. The vblank
 * count, vblank interrupt and handler stay on the ticker. Completions are
 * polled wherever one may have become possible: after each drain, on the
 * beat, and while the guest waits on or polls the flip status. */
#define GCM_FLIP_PERIOD_NS 16666667ull
static int s_flip_done_any;
static u64 s_flip_done_ns;
static unsigned long long s_flip_adaptive_completions;
static u64 (*s_flip_clock)(void) = get_timestamp_ns;   /* tests substitute it */
static int gcm_flip_adaptive(void)
{
    if (s_flip_pacing < 0) {
        const char* e = getenv("PS3RECOMP_GCM_FLIP_PACING");
        s_flip_pacing = e && !strcmp(e, "adaptive");
        if (s_flip_pacing)
            fprintf(stderr, "[flip pacing] adaptive: an executed flip completes one period after the last\n");
    }
    return s_flip_pacing;
}
static void gcm_flip_adaptive_poll(void)
{
    if (!gcm_flip_adaptive()) return;
    const u64 now = s_flip_clock();
    FLIP_LOCK();
    const int due = !s_flip_done_any || now - s_flip_done_ns >= GCM_FLIP_PERIOD_NS;
    const int complete = due && s_flip_status == CELL_GCM_FLIP_STATUS_WAITING && gcm_flip_executed_take();
    if (complete) { s_flip_tick_seq = s_flip_req_seq; s_flip_done_ns = now; s_flip_done_any = 1; }
    FLIP_UNLOCK();
    if (!complete) return;
    GCM_PENDING_SET(2);
    if (++s_flip_adaptive_completions % 600ull == 0)
        fprintf(stderr, "[flip pacing] adaptive completions=%llu\n", s_flip_adaptive_completions);
}

/* Called by the vblank ticker thread. NO guest code -- advance the vblank count
 * and mark a vblank+flip tick pending for the main thread to deliver. */
static u32 s_fifo_getoff;   /* tentative: defined below */

void cellGcm_request_tick(void)
{
    s_vblank_count++;
    if (gcm_flip_adaptive()) { GCM_PENDING_SET(1); gcm_flip_adaptive_poll(); return; }
    /* GCM_FLIP_NEEDS_FIFO=1: only mark a flip pending once the walker has
     * actually consumed up to `put`.
     *
     * A title's fifo-finish can use flip status as a fast path -- Twisted
     * Metal's reads it first and, if the flip is done, skips waiting for `get`
     * entirely. Completing a flip on the 60 Hz beat regardless of FIFO
     * progress therefore tells it the RSX has caught up when it has not, and
     * it recycles a FIFO block the walker is still inside, overwriting the
     * JUMP out of it. Off by default: a title whose FIFO never drains would
     * stop flipping entirely. */
    { static int need = -1;
      if (need < 0) { const char* e = getenv("GCM_FLIP_NEEDS_FIFO"); need = e ? atoi(e) : 0; }
      if (need) {
          u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
          const int flip = s_fifo_getoff == put;
          if (flip) { FLIP_LOCK(); s_flip_tick_seq = s_flip_req_seq; s_last_flip_time = ps3_system_time_us(); FLIP_UNLOCK(); }
          GCM_PENDING_SET(flip ? 3 : 1);
          return;
      } }
    /* A flip queued in the command stream completes when the drain reaches
     * its marker, as on the RSX; until then this beat is a vblank only.
     * Completing it on the beat told Twisted Metal the RSX had finished frames
     * it had not reached, and the title rebuilt command segments the walker
     * was still waiting to execute. Flips that never went through the stream
     * are unaffected. The completion is stamped with the flip requested last
     * (see ppu_gcm_pump). */
    if (gcm_flip_executed_take()) {
        FLIP_LOCK(); s_flip_tick_seq = s_flip_req_seq; s_last_flip_time = ps3_system_time_us(); FLIP_UNLOCK();
        GCM_PENDING_SET(3);
    } else {
        GCM_PENDING_SET(1);
    }
}

/* Deliver pending handlers on the calling host thread. Serialize the entire
 * claim-and-deliver sequence across threads: an HLE boundary and a host ticker
 * may both pump, and newer causes must not overtake already claimed callbacks.
 * A nonblocking guard also prevents nested callbacks from reentering. Leave
 * pending notifications untouched when another pump is active. */
#ifdef _WIN32
/* For sys_semaphore_wait. A guest thread blocked there also waits on this
 * event and, when it fires, runs *pump (ppu_gcm_pump) to deliver what is
 * pending, as a timer sleep or an HLE call does. Without it a flip handler
 * waits for some guest thread to reach one of those: about 1 ms a frame in
 * God of War HD, whose main thread sits in a semaphore wait until its flip
 * handler posts that semaphore. */
void ppu_gcm_pump(void);
void* ppu_gcm_wait_pump(void (**pump)(void))
{
    if (!s_gcm_pump_ev) {
        HANDLE e = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (e && InterlockedCompareExchangePointer((PVOID volatile*)&s_gcm_pump_ev, e, NULL) != NULL)
            CloseHandle(e);
        if (s_gcm_pending || s_user_pending) gcm_pump_wake();
    }
    *pump = ppu_gcm_pump;
    return (void*)s_gcm_pump_ev;
}
#endif

/* GCM_HANDLER_THREAD=1: deliver the guest's vblank/flip/user handlers only on a
 * dedicated host thread, as the PS3 does on its GCM interrupt thread. Pumped at
 * an HLE boundary, a handler runs nested in whatever guest thread made the call
 * and inherits its thread id, so a handler taking a lock that thread already
 * holds re-enters it instead of waiting. MLB The Show 16's lock wrappers record
 * the owner id and unlock only for the recorded owner: its flip handler,
 * delivered inside its DisplayFlip thread, cleared that record, DisplayFlip's
 * own unlock was skipped and the lock leaked, freezing the game. */
void ppu_gcm_pump(void);
static unsigned long s_gcm_intr_tid = 0;
static int gcm_handler_thread_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("GCM_HANDLER_THREAD"); v = (e && *e && *e != '0') ? 1 : 0; }
    return v;
}
/* The handlers run guest code, so the thread gets the host stack a guest PPU
 * thread does (guest_host_thread.h): their call chains are as deep. */
static void gcm_intr_main(void* unused)
{
    (void)unused;
    s_gcm_intr_tid = (unsigned long)GetCurrentThreadId();
#ifdef _WIN32
    for (;;) { ppu_gcm_pump(); Sleep(1); }
#else
    for (;;) { ppu_gcm_pump(); usleep(250); }
#endif
}

void ppu_gcm_pump(void)
{
    /* Every HLE call and timer sleep pumps, tens of thousands of times a
     * second, and almost always nothing is pending. Look before taking the
     * pump and swapping the pending words out: three atomic operations on
     * lines the ticker thread writes. A notification posted just after this
     * read is delivered by the next pump, as one posted while another thread
     * holds the pump is. */
    if (!s_gcm_pending && !s_user_pending) return;
    if (gcm_handler_thread_on() && (unsigned long)GetCurrentThreadId() != s_gcm_intr_tid) {
        static volatile long started = 0;
        if (!started && InterlockedCompareExchange(&started, 1, 0) == 0)
            ps3_guest_host_thread_start(gcm_intr_main, NULL);
        return;   /* only the interrupt thread delivers */
    }
    if (!GCM_PUMP_TRY_ENTER()) return;
    long p = (long)GCM_PENDING_TAKE();
    u64 user = GCM_USER_PENDING_TAKE();
    /* GCM_PUMP_DBG=1: how often each guest handler is actually delivered. */
    { static int d = -1; static unsigned nv, nf, calls;
      if (d < 0) d = getenv("GCM_PUMP_DBG") ? 1 : 0;
      if (d) { calls++; if (p & 1) nv++; if (p & 2) nf++;
               if ((calls % 20000) == 0)
                   fprintf(stderr, "[gcm-pump] calls=%u vblank=%u flip=%u vcount=%u%c",
                           calls, nv, nf, s_vblank_count, 10); } }
    if ((p & 1) && s_vblank_handler_opd && g_ps3_guest_caller) {
        ydkj_restore_handler_opd(s_vblank_handler_opd, s_vblank_handler_code);
        g_ps3_guest_caller(s_vblank_handler_opd, (uint64_t)s_vblank_count,
                           0, 0, 0, 0, 0, 0, 0);
    }
    if (p & 2) {
        /* Delivery waits for a guest thread to reach an HLE call or a timer
         * sleep, so a newer flip may have been requested (status WAITING
         * again) since this completion was marked. Marking DONE then would
         * erase that request: the ticker only completes WAITING flips, so its
         * handler would never run. inFAMOUS 2 writes its next FIFO put from
         * the flip handler, and hung with get == put on exactly that. Leave
         * the newer flip WAITING for the next tick. */
        FLIP_LOCK();
        if (s_flip_tick_seq == s_flip_req_seq)
            s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
        FLIP_UNLOCK();
        if (s_flip_handler_opd && g_ps3_guest_caller) {
            ydkj_restore_handler_opd(s_flip_handler_opd, s_flip_handler_code);
            g_ps3_guest_caller(s_flip_handler_opd, 1, 0, 0, 0, 0, 0, 0, 0);
        }
    }
    if (user) {
        u32 cmd = (u32)user;
        if (s_user_handler_opd && g_ps3_guest_caller)
            g_ps3_guest_caller(s_user_handler_opd, (uint64_t)cmd, 0, 0, 0, 0, 0, 0, 0);
    }
    GCM_PUMP_LEAVE();
}

/* Back-compat: the old direct entry points now just mark a tick pending (so any
 * caller other than the ticker still works) -- delivery stays on the main thread. */
void cellGcmTickVBlank(void) { s_vblank_count++; GCM_PENDING_SET(1); }
/* Only deliver a flip completion when a flip is actually outstanding.
 *
 * Ticking unconditionally at 60 Hz fires the guest's flip handler even when
 * the guest never asked for a flip. A title whose handler touches the flip
 * status then livelocks: Tokyo Jungle's main loop is
 *
 *     do { usleep(100); } while (cellGcmGetFlipStatus() != DONE);
 *     cellGcmResetFlipStatus();
 *
 * and its handler runs code that puts the status back to WAITING, so the
 * poll never saw DONE and the game never rendered another frame. On hardware
 * the callback IS the flip interrupt -- no flip, no callback. */
void cellGcmTickFlip(void)
{
    if (gcm_flip_adaptive()) { gcm_flip_adaptive_poll(); return; }
    /* Same rule as cellGcm_request_tick: a flip still ahead of the drain has
     * not happened yet. */
    FLIP_LOCK();
    const int waiting = s_flip_status == CELL_GCM_FLIP_STATUS_WAITING && gcm_flip_executed_take();
    if (waiting) { s_flip_tick_seq = s_flip_req_seq; s_last_flip_time = ps3_system_time_us(); }
    FLIP_UNLOCK();
    if (waiting) GCM_PENDING_SET(2);
    if (waiting) ps3_trace_instant(PS3_TR_GCM_FLIP_DONE, s_flip_tick_seq, 0);
}

/* Drain the game's GCM FIFO into the RSX backend. Called from the present thread
 * (boot_main vblank_ticker). Not yet active: s_control.put stays 0 because
 * cellGcmGetControlRegister returns a HOST pointer, so the title's put writes
 * don't reach this struct (the control register must live in guest memory for
 * the recompiled code to update it via vm_write). Once that's fixed (+ the title
 * runs past its early self-exit to actually draw), parse get..put here with
 * rsx_process_command_buffer so the game's clears/draws render. */
/* Translate an RSX IO offset to a guest EA via the offset table (1MB pages,
 * populated by cellGcmInit / cellGcmMapMainMemory / MapEaIoAddress). */
static u32 gcm_io2ea(u32 io)
{
    u32 page = io >> 20;
    if (page >= 65536) return 0;
    u16 ea_page = s_ea_address_table[page];
    if (ea_page == 0xFFFF) return 0;
    return ((u32)ea_page << 20) | (io & 0xFFFFFu);
}

/* For the RSX method layer: semaphores aimed at main memory carry IO offsets. */
u32 gcm_io_offset_to_ea(u32 io) { return gcm_io2ea(io); }

/* RSX get pointer (IO offset) + one-deep CALL return slot. The FIFO-wrap
 * recycle path teleports these when it resets a ring without a JUMP command. */
/* Milliseconds on a monotonic clock, for the runtime's own timeouts and rate
 * logs. Off Windows this returned 0, so every interval measured with it was
 * 0 there: rate logs never printed and timeouts never expired. */
unsigned long long ps3_ms_now(void)
{
#ifdef _WIN32
    return (unsigned long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
#endif
}

static u32 s_sema_offset = 0;   /* NV406E semaphore offset (label window) */
static int s_sema_blocked_pass = 0;   /* this drain stopped on a semaphore acquire */
static int s_park_pass = 0;           /* this drain stopped on a self-JUMP park */
static int s_report_hold_pass = 0;    /* this drain stopped on a held GET_REPORT */
/* The park the walker is waiting on (0 = none), the `put` it saw there, and
 * since when it has stood with that put: the jump-park grace in the walker. */
static u32 park_off, park_put;
static unsigned long long park_since;
/* A title whose SPU jobs fill command-buffer holes (Edge geometry reserves a
 * hole as a self-JUMP until the job writes its CALL) sets this hook. While it
 * returns non-zero the walker keeps waiting on the park, as the RSX does,
 * instead of following `put` and dropping the holes still to be filled -- their
 * ring-segment releases with them, after which every geometry job of the frame
 * polled a label nobody would write again. GCM_PARK_HOLD_MAX_MS caps the wait
 * (default 10 s) so a park nobody patches still resyncs. */
int (*g_gcm_park_hold_hook)(u32 park_io, u32 put) = NULL;
static unsigned long long park_first;   /* when this park was first seen */
static unsigned long long gcm_park_hold_max_ms(void)
{
    static long long ms = -1;
    if (ms < 0) { const char* e = getenv("GCM_PARK_HOLD_MAX_MS"); ms = e ? atoll(e) : 10000; }
    return (unsigned long long)ms;
}
/* Backlog past which the drain stops honouring one-flip-per-tick and
 * catches up instead. Sized well above a frame's command list so a
 * title that keeps up never sees this path. */
#define GCM_FIFO_CATCHUP_BYTES 0x10000u
/* How long a self-JUMP park may stand with `put` somewhere else before the
 * drain gives up on it being patched and follows `put` instead.
 * GCM_PARK_GRACE_MS=<ms> sets it. A title that appends after the park, moves
 * `put` there and patches the park last needs it longer: God of War HD,
 * loading its menu, has taken more than 50 ms between the two stores, and
 * following `put` dropped the commands in between, a fence with them, so
 * the boot stopped. The RSX itself would just wait. */
#define GCM_PARK_GRACE_MS 50ull
/* That is for a park that marks the end of a segment: it was the write head
 * once (s_put_seen: the last ones the drain saw). Any other is a hole in a
 * command list. An SPU job or another thread writes the missing commands over
 * it (Edge geometry reserves them so), and following `put` instead drops the
 * rest of the frame: one Starhawk job came later than 50 ms, and the game then
 * waited on its label for the rest of the run. A hole is given up too, so that
 * a job that never ran cannot stop the FIFO for good, but only after this long.
 * If that ever happens the title does abandon its parks, and all of them get
 * the short grace from then on. GCM_PARK_GRACE_MS sets both. */
#ifndef GCM_HOLE_GRACE_MS
#define GCM_HOLE_GRACE_MS 10000ull
#endif
static u32 s_put_seen[8];
static int s_hole_expired;
static unsigned long long gcm_park_grace_ms(int hole)
{
    static long long ms = -1, hole_ms;
    if (ms < 0) { const char* e = getenv("GCM_PARK_GRACE_MS");
                  ms = e ? atoll(e) : (long long)GCM_PARK_GRACE_MS;
                  hole_ms = e ? ms : (long long)GCM_HOLE_GRACE_MS; }
    return (unsigned long long)(hole ? hole_ms : ms);
}
/* How close `current` must get to `end` before the runtime will recycle a ring
 * on the title's behalf. One gcmReserve is 8 bytes; a page of slack keeps a
 * title that is merely near the end from being touched. */
#define GCM_RECYCLE_SLACK 0x1000u
/* How far past the ring's start the walker must have read before the runtime
 * will recycle on the title's behalf. The guest resumes writing at `begin`, so
 * this is the amount of already-consumed head room it gets. */
#define GCM_RECYCLE_MARGIN 0x20000u
static u32 gcm_ea2io(u32 ea);   /* defined with the wrap callback below */
static u32 s_fifo_getoff  = 0;
/* Backward JUMPs the walker has taken. The ring recycle waits for this to move:
 * it is the walker following the JUMP-to-begin the recycle wrote, i.e. having
 * consumed the whole tail. g_gcm_fifo_drained_ea == begin cannot say that on its
 * own, because it is also begin before the walker has moved at all. */
static volatile u32 s_fifo_back_jumps = 0;
/* Set while the title's buffer-full callback (cellGcm_fifo_recycle) is waiting
 * for the walker. Its context still reads current == end then, which is exactly
 * what the drain's own overrun recycle looks for; firing that under the
 * callback teleports get to begin and drops the tail the callback is waiting on. */
static volatile int s_fifo_recycle_waiting = 0;

/* Bytes the walker is behind the writer. Linear while put >= get. Once the
 * title's ring wraps, put sits BEHIND get and the backlog is the rest of the
 * ring plus everything from its start to put -- nearly the whole ring, not
 * nothing. Only computed when both pointers lie inside the title's own ring;
 * any other layout (segments linked by JUMPs) reports 0, as before. */
static u32 gcm_fifo_backlog(u32 put, u32 get)
{
    if (put >= get) return put - get;
    if (!s_gcm_context_ea) return 0;
    /* In segments the context holds only the current one; the ring is fixed. */
    u32 b = gcm_ea2io(s_seg_size ? s_ring_begin : vm_read32(s_gcm_context_ea + 0x0));
    u32 e = gcm_ea2io(s_seg_size ? s_ring_end : vm_read32(s_gcm_context_ea + 0x4));
    if (b == 0xFFFFFFFFu || e == 0xFFFFFFFFu || e <= b) return 0;
    if (get < b || get > e || put < b || put > e) return 0;
    return (e - get) + (put - b);
}
static u32 s_last_ring_off = 0;   /* last offset the walker actually consumed */
static u32 s_fifo_calloff = 0;

/* ---------------------------------------------------------------------------
 * 2D transfer engines (FIFO subchannels != 0).
 *
 * libgcm binds: sub 1/6 = NV0039 (m2mf buffer copy), sub 2 = NV3062 (context
 * surface 2D), sub 3 = NV309E (swizzled surface), sub 4 = NV308A (image from
 * CPU / inline transfer), sub 5 = NV3089 (scaled image).
 *
 * cellGcmSetFragmentProgramParameter patches a fragment program's inline
 * constants by emitting NV3062 (destination surface) + NV308A (COLOR data
 * words) through the FIFO -- it does NOT CPU-write the ucode copy. Without
 * this engine the patched constants stay zero in local memory (demosaic: all
 * its texture-size constants -> UVs scaled by 0 -> uniform output).
 * -----------------------------------------------------------------------*/
extern u32 cellGcmResolveLocated(int local, u32 offset);

static struct {
    u32 dst_dma;      /* NV3062 0x0188 SET_CONTEXT_DMA_IMAGE_DESTIN */
    u32 color_fmt;    /* NV3062 0x0300 SET_COLOR_FORMAT             */
    u32 pitch;        /* NV3062 0x0304 SET_PITCH (dst in bits 16-31) */
    u32 dst_offset;   /* NV3062 0x030C SET_OFFSET_DESTIN            */
    u32 point;        /* NV308A 0x0304 SET_POINT ((y<<16)|x)        */
    u32 size_out;     /* NV308A 0x0308 SET_SIZE_OUT                 */
} s_gcm2d;

static struct {
    u32 src_dma, dst_surf, fmt, op, clip_pt, clip_sz, out_pt, out_sz;
    u32 ds_dx, dt_dy, in_sz, in_fmt, in_off, in_uv;
} s_nv3089;

/* NV309E "swizzled surface" -- the destination object for a scaled-image blit
 * whose target is a swizzled (Morton-ordered) texture rather than a linear
 * surface. Rubber Ducky binds it to the same subchannel this file previously
 * assumed was always NV308A (image-from-CPU), so its SET_OFFSET was being read
 * as an NV308A "point" and the blit destination was never picked up at all.
 * The two are told apart by method 0x0300: NV308A has no such method. */
static struct {
    u32 fmt;        /* 0x0300: (log2h << 24) | (log2w << 16) | format */
    u32 offset;     /* 0x0304: destination offset                     */
    int active;
    int subch;      /* which subchannel NV309E is bound to. Per-subchannel:
                     * this title has NV309E on 4 and NV308A on 5, and a global
                     * flag made 5's NV308A POINT (also 0x0304) be swallowed as
                     * an NV309E offset, breaking every inline transfer. */
} s_nv309e;

/* NV0039 memory-to-memory copy (cellGcmSetTransferData), its registers from
 * 0x030C on in order. */
static struct {
    u32 src_dma, dst_dma;
    u32 off_in, off_out, pitch_in, pitch_out, line_len, lines, format;
} s_nv0039;

/* What each FIFO subchannel drives (rsx_subchannel.h). */
static rsx_subchannels s_subch;

/* Execute one NV3089 blit into the currently-bound NV3062 destination surface.
 * Point-sampled: ds/dx and dt/dy are 20.12 fixed point and are 0x100000 (1.0)
 * for the straight uploads this exists for; a scaled blit still lands, just
 * without filtering. */
/* Morton/Z-order offset for an NV309E swizzled surface: interleave the low
 * min(l2w,l2h) bits of x and y, then append the remaining bits of the larger
 * dimension above them. */
static u32 nv309e_swz(u32 x, u32 y, u32 l2w, u32 l2h)
{
    u32 n = l2w < l2h ? l2w : l2h, off = 0;
    for (u32 i = 0; i < n; i++)
        off |= (((x >> i) & 1u) << (2 * i)) | (((y >> i) & 1u) << (2 * i + 1));
    if (l2w > l2h)      off |= (x >> n) << (2 * n);
    else if (l2h > l2w) off |= (y >> n) << (2 * n);
    return off;
}

/* IMAGE_IN_POINT is 12.4 fixed point per axis; DS_DX / DT_DY step the source in 20 fractional bits (1.0 = 0x100000).
 * The origin in the steps' scale is therefore origin << 16: an origin of one texel (0x10) is 0x100000. */
static inline u64 nv3089_origin(u32 p) { return (u64)p << 16; }

/* The draw engine renders on the host GPU, so the scene a title copies out
 * with NV3089 is not in guest memory, and what it copies in never reaches the
 * engine's surfaces. Around the guest-memory copy below: write the source
 * rectangle back from any engine surface first, and push the written
 * rectangle into any engine surface after. 32-bit pixels only.
 *
 * The live renderer has the same gap and takes the same two calls
 * (rsx_live_draw_guest_read / _wrote, LD_NV3089_GUEST); it also wants the
 * other end of the copy, because it keeps local -> local copies on the GPU. */
/* GCM_BLIT_WAIT_JOBS_MS=<ms> (default 0 = off): before a main-memory -> local
 * copy, wait up to that long for the title's SPU jobs to finish.
 *
 * An experiment for Twisted Metal. Its final image is composed by jobs that
 * work on main-memory copies of the frame's layers, and the result comes back
 * with an NV3089 copy from main memory into a local surface. Nothing in the
 * command stream orders that copy after the jobs: on the console the RSX gets
 * there late enough. Here the picture is right only while the walker is slow
 * -- every change that let it reach the copy sooner (present at each flip,
 * flip snapshots, early GPU submits) showed half-composed frames. The title
 * already tells the walker whether jobs are queued or running
 * (g_gcm_park_hold_hook, set for the Edge holes); this waits on that same
 * answer, bounded, so a job that itself waits on the RSX cannot deadlock. */
/* The precise form of that wait, when the title provides it: non-zero while a
 * job that writes the main-memory range [src_ea, src_ea + bytes) is queued or
 * running. Waiting on every job (the hook above) restored the picture and
 * gave back the speed: it also waits for the next frame's geometry jobs.
 * GCM_BLIT_WAIT_MS bounds it (default 50, 0 = off). GCM_BLIT_WAIT_JOBS_MS, when
 * set, selects the wait on every job instead. */
int (*g_gcm_blit_wait_hook)(u32 src_ea, u32 bytes) = NULL;

static void nv3089_wait_jobs(u32 src_ea, u32 bytes)
{
    static long long all_ms = -1, max_ms = -1;
    static unsigned long long n_waits, n_timeouts, total_ms;
    if (max_ms < 0) {
        const char* ea = getenv("GCM_BLIT_WAIT_JOBS_MS");
        const char* em = getenv("GCM_BLIT_WAIT_MS");
        all_ms = ea ? atoll(ea) : 0;
        if (all_ms < 0) all_ms = 0;
        max_ms = em ? atoll(em) : 50;
        if (max_ms < 0) max_ms = 0;
        fprintf(stderr, "[blit-wait] main -> local NV3089 copies: GCM_BLIT_WAIT_JOBS_MS=%lld "
                        "(wait for every SPU job), GCM_BLIT_WAIT_MS=%lld (wait for the jobs "
                        "that write the source, when the title reports them: %s)\n",
                all_ms, max_ms, g_gcm_blit_wait_hook ? "yes" : "no");
    }
    const int precise = !all_ms && g_gcm_blit_wait_hook != NULL;
    const unsigned long long limit = (unsigned long long)(precise ? max_ms : all_ms);
    if (!limit) return;
    if (!precise && !g_gcm_park_hold_hook) return;
#define NV3089_JOBS_BUSY() (precise ? g_gcm_blit_wait_hook(src_ea, bytes) : g_gcm_park_hold_hook(0, 0))
    if (!NV3089_JOBS_BUSY()) return;
    const unsigned long long t0 = ps3_ms_now();
    unsigned long long now = t0;
    int busy = 1;
    while ((busy = NV3089_JOBS_BUSY()) != 0 && (now = ps3_ms_now()) - t0 < limit) {
#ifdef _WIN32
        Sleep(0);
#else
        sched_yield();
#endif
    }
#undef NV3089_JOBS_BUSY
    n_waits++;
    total_ms += now - t0;
    if (busy) n_timeouts++;
    if (n_waits == 1ull || (n_waits % 512ull) == 0)
        fprintf(stderr, "[blit-wait] %llu waits (%s), %llu timed out, %.2f ms each\n",
                n_waits, precise ? "jobs writing the source" : "every job", n_timeouts,
                (double)total_ms / (double)n_waits);
}

static void nv3089_engine_read(u32 in_pitch, u32 out_w, u32 out_h)
{
    const int live = !rsx_draw_engine_enabled() && rsx_live_draw_enabled();
    /* Source in main memory, destination local: the bytes about to be copied
     * are the title's own (see nv3089_wait_jobs). */
    if (live && s_nv3089.src_dma == 0xFEED0001u && s_gcm2d.dst_dma != 0xFEED0001u) {
        const u32 rows = (s_nv3089.in_sz >> 16) ? (s_nv3089.in_sz >> 16) : out_h;
        nv3089_wait_jobs(cellGcmResolveLocated(0, s_nv3089.in_off), in_pitch * rows);
    }
    if ((!rsx_draw_engine_enabled() && !live) || !out_w || !out_h) return;
    const u32 u0 = s_nv3089.in_uv & 0xFFFF, v0 = s_nv3089.in_uv >> 16;   /* 12.4 */
    const u32 sx0 = (u32)(nv3089_origin(u0) >> 20), sy0 = (u32)(nv3089_origin(v0) >> 20);
    const u32 sx1 = (u32)((nv3089_origin(u0) + (u64)(out_w - 1) * s_nv3089.ds_dx) >> 20);
    const u32 sy1 = (u32)((nv3089_origin(v0) + (u64)(out_h - 1) * s_nv3089.dt_dy) >> 20);
    if (sx1 < sx0 || sy1 < sy0) return;
    const u32 loc = (s_nv3089.src_dma != 0xFEED0001u) ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
    if (live) {
        /* A swizzled (NV309E) destination is written by the guest copy only,
         * so it counts as main memory: the source must be read back. */
        const u32 dloc = (!s_nv309e.active && s_gcm2d.dst_dma != 0xFEED0001u)
                             ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
        rsx_live_draw_guest_read(loc, s_nv3089.in_off + sy0 * in_pitch + sx0 * 4u, in_pitch,
                                 sx1 - sx0 + 1u, sy1 - sy0 + 1u, dloc);
        return;
    }
    rsx_draw_engine_guest_read(loc, s_nv3089.in_off + sy0 * in_pitch + sx0 * 4u, in_pitch,
                               sx1 - sx0 + 1u, sy1 - sy0 + 1u);
}

static void nv3089_engine_wrote(u32 dst_pitch, u32 x0, u32 y0, u32 x1, u32 y1)
{
    const int live = !rsx_draw_engine_enabled() && rsx_live_draw_enabled();
    if ((!rsx_draw_engine_enabled() && !live) || x1 <= x0 || y1 <= y0) return;
    const u32 loc = (s_gcm2d.dst_dma != 0xFEED0001u) ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
    if (live) {
        const u32 sloc = (s_nv3089.src_dma != 0xFEED0001u) ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
        rsx_live_draw_guest_wrote(loc, s_gcm2d.dst_offset + y0 * dst_pitch + x0 * 4u, dst_pitch,
                                  x1 - x0, y1 - y0, sloc);
        return;
    }
    rsx_draw_engine_guest_wrote(loc, s_gcm2d.dst_offset + y0 * dst_pitch + x0 * 4u, dst_pitch,
                                x1 - x0, y1 - y0);
}

/* A guest-memory row copy with the same reservation bookkeeping a coherent
 * PPU store does (ppu_loader.cpp VM_WRITE_COH), once per row instead of per
 * pixel: an SPU holding a reservation on a 128-byte line the row overwrites
 * loses it and gets its lost-reservation event. The two byte swaps a
 * vm_read32/vm_write32 pair does cancel, so the bytes move verbatim. */
static void gcm_store(u32 d, const u8* src, u32 n)
{
    extern u8* vm_base;
    const u32 l0 = d & ~127u, l1 = (d + n - 1) & ~127u;
    int reserved = 0;
    for (u32 a = l0; a <= l1 && !reserved; a += 128) reserved = spu_coh_is_reserved(a);
    if (!reserved) { memmove(vm_base + d, src, n); return; }
    spu_lockline_lock();
    memmove(vm_base + d, src, n);
    for (u32 a = l0; a <= l1; a += 128)
        if (spu_coh_is_reserved(a)) spu_coh_notify_write(a);
    spu_lockline_unlock();
}

static void gcm_row_copy(u32 d, u32 s, u32 n)
{
    extern u8* vm_base;
    gcm_store(d, vm_base + s, n);
}

/* Guest memory as the 2D engines reach it, for the tiled range copies
 * (rsx_tiling.h): a write keeps gcm_store's reservation bookkeeping. */
static u8* gcm_tiled_ptr(void* user, u32 location, u32 offset, u32 len)
{
    extern u8* vm_base;
    (void)user;
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea || !len || (u64)ea + len > (ppu_vm_size ? ppu_vm_size : VM_TOTAL_SIZE)) return NULL;
    return vm_base + ea;
}

static void gcm_tiled_store(void* user, u8* dst, const u8* src, u32 len)
{
    extern u8* vm_base;
    (void)user;
    gcm_store((u32)(dst - vm_base), src, len);
}

static const rsx_tiled_mem s_gcm_mem = { gcm_tiled_ptr, gcm_tiled_store, NULL };

/* Whether `rows` rows of `pitch` bytes at `offset` touch a tile bound over
 * main memory (always 0 for local memory, whose tiles are transparent). */
static int gcm_rect_tiled(int local, u32 offset, u32 pitch, u32 rows)
{
    rsx_tile t;
    if (local || !rsx_tiling_active()) return 0;
    const u64 len = (u64)pitch * (rows ? rows : 1u);
    return rsx_tiling_find(RSX_LOCATION_MAIN, offset, len > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)len, &t);
}

/* Scratch rows for the copies that go through the tiling; FIFO thread only. */
static u8* gcm_rows(u32 bytes)
{
    static u8* rows;
    static u32 cap;
    if (cap < bytes) {
        u8* n = (u8*)realloc(rows, bytes);
        if (!n) return NULL;
        rows = n;
        cap = bytes;
    }
    return rows;
}

static void nv3089_blit(void)
{
    u32 out_w = s_nv3089.out_sz & 0xFFFF, out_h = s_nv3089.out_sz >> 16;
    u32 out_x = s_nv3089.out_pt & 0xFFFF, out_y = s_nv3089.out_pt >> 16;
    u32 in_pitch = s_nv3089.in_fmt & 0xFFFF;
    u32 dst_pitch = s_gcm2d.pitch >> 16;
    if (!out_w || !out_h || !in_pitch || !dst_pitch) return;
    /* NV3089_GATE=<file>: log every blit's geometry while <file> exists, so a
     * capture covers the scene of interest instead of the first N since boot. */
    { static const char* gate = (const char*)-1; static unsigned poll; static int open_gate;
      if (gate == (const char*)-1) gate = getenv("NV3089_GATE");
      if (gate) {
          if ((poll++ & 63u) == 0) { FILE* g = fopen(gate, "rb"); open_gate = g != NULL; if (g) fclose(g); }
          if (open_gate) {
              int _sl = (s_nv3089.src_dma != 0xFEED0001u), _dl = (s_gcm2d.dst_dma != 0xFEED0001u);
              printf("[NV3089G] fmt=0x%X out=%ux%u at %u,%u in=%ux%u uv=0x%08X ds=0x%X dt=0x%X src=0x%08X/%u dst=0x%08X/%u swz=%d%c",
                     s_nv3089.fmt & 0xFF, out_w, out_h, out_x, out_y,
                     s_nv3089.in_sz & 0xFFFF, s_nv3089.in_sz >> 16, s_nv3089.in_uv,
                     s_nv3089.ds_dx, s_nv3089.dt_dy,
                     cellGcmResolveLocated(_sl, s_nv3089.in_off), in_pitch,
                     cellGcmResolveLocated(_dl, s_gcm2d.dst_offset), dst_pitch,
                     s_nv309e.active, 10);
          }
      } }
    rsx_backend* copy_backend = rsx_get_backend();
    if (copy_backend && copy_backend->surface_copy &&
        s_nv3089.ds_dx == 0x100000u && s_nv3089.dt_dy == 0x100000u &&
        in_pitch == dst_pitch && s_nv3089.in_uv == 0 && s_nv3089.out_pt == 0 &&
        !s_nv309e.active && s_nv3089.src_dma == 0xFEED0000u &&
        s_gcm2d.dst_dma == 0xFEED0000u && (s_nv3089.fmt & 255) == 3)
        copy_backend->surface_copy(s_nv3089.in_off, s_gcm2d.dst_offset,
                                   in_pitch, out_w, out_h);
    /* A copy out of a surface the live renderer drew exists only on the GPU;
     * mirror 1:1 blits there too (the guest-memory copy below still runs). */
    if (s_nv3089.ds_dx == 0x100000u && s_nv3089.dt_dy == 0x100000u &&
        rsx_live_draw_enabled()) {
        const u32 u0 = (s_nv3089.in_uv & 0xFFFF) >> 4, v0 = (s_nv3089.in_uv >> 16) >> 4;
        const int sl = (s_nv3089.src_dma != 0xFEED0001u);
        const int dl = (s_gcm2d.dst_dma  != 0xFEED0001u);
        rsx_live_draw_blit(sl ? 0u : 1u, s_nv3089.in_off + v0 * in_pitch + u0 * 4u, in_pitch,
                           dl ? 0u : 1u, s_gcm2d.dst_offset + (s_nv3089.out_pt >> 16) * dst_pitch
                                         + (s_nv3089.out_pt & 0xFFFF) * 4u, dst_pitch,
                           out_w, out_h);
    } else if (rsx_live_draw_enabled()) {
        /* Scaled: a resolve. Copy it on the GPU into the display buffer; fall
         * back to presenting the source when that cannot be done. */
        const u32 sl = s_nv3089.src_dma != 0xFEED0001u ? 0u : 1u;
        const u32 dl = s_gcm2d.dst_dma  != 0xFEED0001u ? 0u : 1u;
        const u32 u0 = (s_nv3089.in_uv & 0xFFFF) >> 4, v0 = (s_nv3089.in_uv >> 16) >> 4;
        const int rok = rsx_live_draw_resolve_blit(sl, s_nv3089.in_off + v0 * in_pitch + u0 * 4u, in_pitch,
                                        s_nv3089.ds_dx, s_nv3089.dt_dy, dl, s_gcm2d.dst_offset,
                                        dst_pitch, out_x, out_y, out_w, out_h);
        if (!rok && s_nv3089.in_uv <= 0x00100010u && !s_nv3089.out_pt)
            rsx_live_draw_note_resolve(sl, s_nv3089.in_off, dl, s_gcm2d.dst_offset);
    }
    /* Only the 32-bit colour formats are handled; anything else would need a
     * per-format converter and is better skipped loudly than written wrong. */
    u32 f = s_nv3089.fmt & 0xFF;
    /* NOTE: format 0x3 appears here as a downsample chain (1024x512 -> 1024x256
     * -> 512x128 -> 256x64 -> 128x32, all into one destination) that builds a
     * mip/blur pyramid, and skipping it leaves that texture empty. Treating it
     * as 4-byte A8R8G8B8 like 7/8/0xD is WRONG -- it floods the scene blue
     * (flat-blue coverage 17k -> 537k pixels), so its pixel layout differs.
     * Decode it properly before enabling; do not just add it to this list. */
    /* NV309E swizzled destination. Colour format 0x3 is A8R8G8B8 in the
     * scaled-image enum; this title uses it to build a mip/blur pyramid into a
     * swizzled texture (1024x512 -> 1024x256 -> ... all through NV309E).
     * Writing it LINEARLY into the NV3062 destination is what flooded the scene
     * blue -- wrong destination and wrong layout. */
    { u32 l2w = (s_nv309e.fmt >> 16) & 0xFF, l2h = (s_nv309e.fmt >> 24) & 0xFF;
      static int en = -1;
      /* On by default: this is the mip/blur pyramid. Without it textures have
       * no mip levels, which shows up as aliased blocky tiles and a noise patch
       * where a minified surface should be, and the shell that samples the
       * pyramid draws untextured. NV309E_BLIT=0 disables. */
      if (en < 0) { const char* e = getenv("NV309E_BLIT"); en = e ? atoi(e) : 1; }
      if (en && f == 3 && s_nv309e.active && s_nv309e.offset &&
          (1u << l2w) == out_w && (1u << l2h) == out_h) {
        int sl = (s_nv3089.src_dma != 0xFEED0001u);
        u32 src2 = cellGcmResolveLocated(sl, s_nv3089.in_off);
        u32 dst2 = cellGcmResolveLocated(1, s_nv309e.offset);
        u32 u0b = s_nv3089.in_uv & 0xFFFF, v0b = s_nv3089.in_uv >> 16;
        nv3089_engine_read(in_pitch, out_w, out_h);
        /* A source in tiled main memory is read a row at a time through the
         * tiling, up to the last texel the row samples. */
        const int stiled = gcm_rect_tiled(sl, s_nv3089.in_off, in_pitch, s_nv3089.in_sz >> 16);
        const u32 sw = (u32)((nv3089_origin(u0b) + (u64)(out_w - 1u) * s_nv3089.ds_dx) >> 20) + 1u;
        u8* trow = stiled ? gcm_rows(sw * 4u) : NULL;
        if (stiled && !trow) return;
        /* Copy words verbatim through raw pointers rather than vm_read32/
         * vm_write32: this moves ~500k pixels per blit and several blits run per
         * frame, and the two byte swaps would cancel anyway. */
        { extern u8* vm_base;
          const u8* sbase = vm_base + src2;
          u8* dbase = vm_base + dst2;
          for (u32 y = 0; y < out_h; y++) {
              u64 sv = nv3089_origin(v0b) + (u64)y * s_nv3089.dt_dy;
              const u8* srow = sbase + (u32)(sv >> 20) * in_pitch;
              if (stiled) {
                  rsx_tiled_read(&s_gcm_mem, RSX_LOCATION_MAIN, s_nv3089.in_off + (u32)(sv >> 20) * in_pitch,
                                 trow, sw * 4u);
                  srow = trow;
              }
              for (u32 x = 0; x < out_w; x++) {
                  u64 su = nv3089_origin(u0b) + (u64)x * s_nv3089.ds_dx;
                  memcpy(dbase + (u64)nv309e_swz(x, y, l2w, l2h) * 4,
                         srow + (u32)(su >> 20) * 4, 4);
              }
          } }
        { static int _n = 0; static int cap = -1;
          if (cap < 0) { const char* e = getenv("NV3089_DBG"); cap = e ? atoi(e) : 0; }
          if (cap && _n < cap) { _n++;
            printf("[NV3089] swizzled %ux%u fmt=0x%X src=0x%08X -> NV309E dst=0x%08X%c",
                   out_w, out_h, f, src2, dst2, 10); } }
        return;
      } }
    /* 0x3 is A8R8G8B8 in the scaled-image format enum. This title uses it for
     * two different things: the swizzled mip/blur pyramid handled above, and
     * (with a LINEAR NV3062 destination) copies of the rendered scene surface
     * into the textures its water and effects sample -- e.g.
     * src=0xCE340000 (the scene) -> dst=0xC3746200, which is the single most
     * sampled blended texture in the frame. Skipping those left every one of
     * those textures empty. Same 4-byte pixel layout as the formats already
     * handled. */
    if (f != 3 /* A8R8G8B8 (scale-format enum) */ &&
        f != 7 /* A8R8G8B8 */ && f != 8 /* X8R8G8B8 */ && f != 0xD /* A8B8G8R8 */) {
        /* Log the GEOMETRY of a skipped blit, not just the format: a full-screen
         * copy from the scene surface to a registered display buffer is the
         * composite this title needs, and is worth telling apart from some
         * incidental small transfer. */
        { int _sl = (s_nv3089.src_dma != 0xFEED0001u);
          int _dl = (s_gcm2d.dst_dma  != 0xFEED0001u);
          printf("[NV3089] SKIPPED fmt=0x%X  %ux%u  src=0x%08X(pitch %u,%s) -> dst=0x%08X(pitch %u,%s) at %u,%u%c",
                 f, out_w, out_h,
                 cellGcmResolveLocated(_sl, s_nv3089.in_off), in_pitch, _sl?"LOCAL":"MAIN",
                 cellGcmResolveLocated(_dl, s_gcm2d.dst_offset), dst_pitch, _dl?"LOCAL":"MAIN",
                 out_x, out_y, 10); }
        static int _w = 0;
        if (PS3_LOG_FIRST(_w, 4)) printf("[NV3089] unsupported colour format 0x%X, blit skipped\n", f);
        return;
    }
    int src_local = (s_nv3089.src_dma != 0xFEED0001u);
    int dst_local = (s_gcm2d.dst_dma  != 0xFEED0001u);
    u32 src = cellGcmResolveLocated(src_local, s_nv3089.in_off);
    u32 dst = cellGcmResolveLocated(dst_local, s_gcm2d.dst_offset);
    u32 u0 = s_nv3089.in_uv & 0xFFFF, v0 = s_nv3089.in_uv >> 16;   /* 12.4 start */
    /* Clip to SET_CLIP_POINT/SIZE (destination coordinates). A title tiling a
     * resolve in 512x512 blocks relies on it to stop at the surface edge:
     * Tornado Outbreak's bottom band is 512 rows tall with 208 left in the
     * display buffer, and writing all 512 ran on into the VRAM after it --
     * where its full-screen quad's vertices were staged, so the quad drew with
     * all-zero positions. A zero clip size means unclipped. */
    u32 cx0 = s_nv3089.clip_pt & 0xFFFF, cy0 = s_nv3089.clip_pt >> 16;
    u32 cx1 = (s_nv3089.clip_sz & 0xFFFF) ? cx0 + (s_nv3089.clip_sz & 0xFFFF) : 0xFFFFFFFFu;
    u32 cy1 = (s_nv3089.clip_sz >> 16)    ? cy0 + (s_nv3089.clip_sz >> 16)    : 0xFFFFFFFFu;
    /* Bytes per pixel from the SDK enums (CELL_GCM_TRANSFER_SCALE_FORMAT_*:
     * 7 = R5G6B5, 8 = Y8 -- not 32-bit as they were once labelled). When the
     * destination surface format agrees it is a plain copy of that width; a
     * real format conversion keeps the old 4-byte copy rather than guess. */
    u32 sbpp = (f == 7) ? 2u : (f == 8) ? 1u : 4u;
    u32 dbpp = (s_gcm2d.color_fmt == 4u /* R5G6B5 */) ? 2u
             : (s_gcm2d.color_fmt == 1u /* Y8 */)     ? 1u : 4u;
    u32 bpp = (sbpp == dbpp) ? sbpp : 4u;
    if (bpp == 4) nv3089_engine_read(in_pitch, out_w, out_h);
    /* NV3089_ROWCOPY (default 1): an unscaled blit copies a row at a time.
     * The per-pixel loop pays a vm_read32 and a vm_write32 per pixel -- the
     * bounds and null-store checks, the store hooks, a reservation lookup and
     * two byte swaps that cancel -- and a title that copies 1280x720 surfaces
     * to main memory every frame (inFAMOUS 2 does, for its SPU lighting)
     * spent a quarter of the FIFO thread there. NV3089_ROWCOPY=0 keeps the
     * per-pixel copy, which is what the PPU store watches see. */
    static int rowcopy = -1;
    if (rowcopy < 0) { const char* e = getenv("NV3089_ROWCOPY"); rowcopy = e ? atoi(e) : 1; }
    /* A side in tiled main memory goes through the tiling (rsx_tiling.h).
     * A retail title downsamples its scene and depth into a tiled main-memory
     * region for an SPU depth-of-field job while aiming. */
    const u32 in_w = s_nv3089.in_sz & 0xFFFF;
    if (in_w && (gcm_rect_tiled(src_local, s_nv3089.in_off, in_pitch, s_nv3089.in_sz >> 16) ||
                 gcm_rect_tiled(dst_local, s_gcm2d.dst_offset, dst_pitch, out_y + out_h))) {
        /* Row at a time: the source row read as the RSX sees it, the
         * destination row built linearly and written the same way. */
        u8* srow = gcm_rows((in_w + out_w) * bpp);
        if (!srow) return;
        u8* drow = srow + in_w * bpp;
        const u32 sloc = src_local ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
        const u32 dloc = dst_local ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
        u32 xa = 0, xb = out_w;
        if (out_x < cx0) xa = cx0 - out_x;
        if ((u64)out_x + xb > cx1) xb = cx1 > out_x ? cx1 - out_x : 0;
        for (u32 y = 0; y < out_h && xa < xb; y++) {
            const u32 dy = out_y + y;
            if (dy < cy0 || dy >= cy1) continue;
            const u32 sy = (u32)((nv3089_origin(v0) + (u64)y * s_nv3089.dt_dy) >> 20);
            rsx_tiled_read(&s_gcm_mem, sloc, s_nv3089.in_off + sy * in_pitch, srow, in_w * bpp);
            for (u32 x = xa; x < xb; x++) {
                u32 sx = (u32)((nv3089_origin(u0) + (u64)x * s_nv3089.ds_dx) >> 20);
                if (sx >= in_w) sx = in_w - 1u;
                memcpy(drow + x * bpp, srow + sx * bpp, bpp);
            }
            rsx_tiled_write(&s_gcm_mem, dloc, s_gcm2d.dst_offset + dy * dst_pitch + (out_x + xa) * bpp,
                            drow + xa * bpp, (xb - xa) * bpp);
        }
    } else
    if (rowcopy && s_nv3089.ds_dx == 0x100000u && s_nv3089.dt_dy == 0x100000u) {
        /* the source start in whole texels: IMAGE_IN_POINT is 12.4 */
        const u32 sx0 = (u32)(nv3089_origin(u0) >> 20), sy0 = (u32)(nv3089_origin(v0) >> 20);
        u32 xa = 0, xb = out_w;                       /* destination x range inside the clip */
        if (out_x < cx0) xa = cx0 - out_x;
        if ((u64)out_x + xb > cx1) xb = cx1 > out_x ? cx1 - out_x : 0;
        if (xa < xb) {
            const u32 n = (xb - xa) * bpp;
            for (u32 y = 0; y < out_h; y++) {
                const u32 dy = out_y + y;
                if (dy < cy0 || dy >= cy1) continue;
                const u64 sa = (u64)src + (u64)(sy0 + y) * in_pitch + (u64)(sx0 + xa) * bpp;
                const u64 da = (u64)dst + (u64)dy * dst_pitch + (u64)(out_x + xa) * bpp;
                if (sa + n > 0x100000000ull || da + n > 0x100000000ull) continue;
                gcm_row_copy((u32)da, (u32)sa, n);
            }
        }
    } else
    for (u32 y = 0; y < out_h; y++) {
        u32 dy = out_y + y;
        if (dy < cy0 || dy >= cy1) continue;
        u64 sv = nv3089_origin(v0) + (u64)y * s_nv3089.dt_dy;
        u32 sy = (u32)(sv >> 20);
        for (u32 x = 0; x < out_w; x++) {
            u32 dx = out_x + x;
            if (dx < cx0 || dx >= cx1) continue;
            u64 su = nv3089_origin(u0) + (u64)x * s_nv3089.ds_dx;
            u32 sx = (u32)(su >> 20);
            u32 s = src + sy * in_pitch + sx * bpp;
            u32 d = dst + dy * dst_pitch + dx * bpp;
            if (bpp == 4)      vm_write32(d, vm_read32(s));
            else if (bpp == 2) vm_write16(d, vm_read16(s));
            else               vm_write8(d, vm_read8(s));
        }
    }
    if (bpp == 4) {
        const u32 x0 = out_x > cx0 ? out_x : cx0, y0 = out_y > cy0 ? out_y : cy0;
        const u32 x1 = (out_x + out_w < cx1) ? out_x + out_w : cx1;
        const u32 y1 = (out_y + out_h < cy1) ? out_y + out_h : cy1;
        nv3089_engine_wrote(dst_pitch, x0, y0, x1, y1);
    }
    { static int _n = 0; static int cap = -1;
      if (cap < 0) { const char* e = getenv("NV3089_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && _n < cap) { _n++;
        printf("[NV3089] %ux%u fmt=0x%X src=0x%08X(pitch %u) -> dst=0x%08X(pitch %u) at %u,%u\n",
               out_w, out_h, f, src, in_pitch, dst, dst_pitch, out_x, out_y); } }
}

/* Copy `lines` lines of `line_len` bytes, one byte every `format & 0xFF` from
 * the source to one every `format >> 8` of the destination. It is how a title
 * moves memory the PPU should not touch: Starhawk closes the gaps in its
 * texture pool with it, and with the copy missing every moved texture was read
 * from an address its bytes had never reached. libgcm also patches fragment
 * program constants in local memory this way. Both pitches are signed. */
static void nv0039_copy(void)
{
    const u32 n = s_nv0039.line_len, step_in = s_nv0039.format & 0xFFu, step_out = (s_nv0039.format >> 8) & 0xFFu;
    const u32 sloc = s_nv0039.src_dma != 0xFEED0001u ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
    const u32 dloc = s_nv0039.dst_dma != 0xFEED0001u ? RSX_LOCATION_LOCAL : RSX_LOCATION_MAIN;
    if (!n || !s_nv0039.lines) return;
    u8* row = gcm_rows(n);
    if (!row) return;
    /* Whole pixels may be a surface only the GPU holds.
     * ponytail: not for a copy that runs bottom up (negative pitch). */
    const int pixels = !((s_nv0039.off_in | s_nv0039.off_out | n) & 3u) && step_in == 1 && step_out == 1 &&
                       (s32)(s_nv0039.pitch_in | s_nv0039.pitch_out) >= 0;
    if (pixels && rsx_draw_engine_enabled())
        rsx_draw_engine_guest_read(sloc, s_nv0039.off_in, s_nv0039.pitch_in, n / 4u, s_nv0039.lines);
    if (pixels && rsx_live_draw_enabled())
        rsx_live_draw_blit(sloc, s_nv0039.off_in, s_nv0039.pitch_in, dloc, s_nv0039.off_out, s_nv0039.pitch_out,
                           n / 4u, s_nv0039.lines);
    for (u32 y = 0; y < s_nv0039.lines; y++) {
        const u32 from = s_nv0039.off_in + y * s_nv0039.pitch_in, to = s_nv0039.off_out + y * s_nv0039.pitch_out;
        if (step_in == 1 && step_out == 1) {
            if (rsx_tiled_read(&s_gcm_mem, sloc, from, row, n)) rsx_tiled_write(&s_gcm_mem, dloc, to, row, n);
        } else for (u32 x = 0; x < n; x++) {
            if (rsx_tiled_read(&s_gcm_mem, sloc, from + x * step_in, row, 1))
                rsx_tiled_write(&s_gcm_mem, dloc, to + x * step_out, row, 1);
        }
    }
    if (pixels && rsx_draw_engine_enabled())
        rsx_draw_engine_guest_wrote(dloc, s_nv0039.off_out, s_nv0039.pitch_out, n / 4u, s_nv0039.lines);
    { static int logged = 0, cap = -1;
      if (cap < 0) { const char* e = getenv("NV0039_DBG"); cap = e ? atoi(e) : 0; }
      if (logged < cap) { logged++;
        printf("[NV0039] %u:0x%08X/%d -> %u:0x%08X/%d, %u bytes x %u, format 0x%X\n", sloc, s_nv0039.off_in,
               (int)s_nv0039.pitch_in, dloc, s_nv0039.off_out, (int)s_nv0039.pitch_out, n, s_nv0039.lines,
               s_nv0039.format); } }
}

static void gcm_2d_method(u32 subch, u32 method, u32 data)
{
    /* GCM2D_TRACE=1: histogram of (subchannel, method) actually seen. The
     * subchannel a title binds each 2D object to is libgcm-version-specific and
     * SET_OBJECT binds are not tracked, so state landing on an unexpected
     * subchannel is silently dropped -- which looks like a blit using stale
     * destination state rather than like missing state. */
    { static int tr = -1;
      if (tr < 0) { const char* e = getenv("GCM2D_TRACE"); tr = e ? atoi(e) : 0; }
      if (tr) {
          static u8 seen[8][1024]; static u64 n = 0;
          u32 mi = (method >> 2) & 1023;
          if (subch < 8 && !seen[subch][mi]) {
              seen[subch][mi] = 1;
              printf("[GCM2D-TRACE] subch=%u method=0x%04X (first, data=0x%08X)%c",
                     subch, method, data, 10);
          }
          if (++n == 400000ull) {
              printf("[GCM2D-TRACE] --- subchannels used: ");
              for (u32 sc = 0; sc < 8; sc++) {
                  u32 c = 0; for (u32 m = 0; m < 1024; m++) c += seen[sc][m];
                  if (c) printf("%u(%u methods) ", sc, c);
              }
              printf("---%c", 10);
          }
      } }
    if (subch == 1) {                       /* NV0039 memory-to-memory copy */
        switch (method) {
        case 0x0184: s_nv0039.src_dma   = data; return;
        case 0x0188: s_nv0039.dst_dma   = data; return;
        case 0x030C: s_nv0039.off_in    = data; return;
        case 0x0310: s_nv0039.off_out   = data; return;
        case 0x0314: s_nv0039.pitch_in  = data; return;
        case 0x0318: s_nv0039.pitch_out = data; return;
        case 0x031C: s_nv0039.line_len  = data; return;
        case 0x0320: s_nv0039.lines     = data; return;
        case 0x0324: s_nv0039.format    = data; return;
        case 0x0328: nv0039_copy(); return;         /* BUFFER_NOTIFY starts it */
        }
        return;
    }
    /* Subchannel bindings are libgcm-version-specific: demosaic's SDK emits
     * dest-surface on sub 3 and image-from-CPU on sub 5
     * (cellGcmSetInlineTransfer: 0x4630C / 0xCA304 / 0xA400 headers); other
     * versions use the classic 2 / 4. Accept both. */
    if (subch == 2 || subch == 3) {         /* NV3062 context surface 2D */
        switch (method) {
        case 0x0184: case 0x0188: s_gcm2d.dst_dma = data; return;
        case 0x0300: s_gcm2d.color_fmt  = data; return;
        case 0x0304: s_gcm2d.pitch      = data; return;
        case 0x030C: s_gcm2d.dst_offset = data; return;
        }
        return;
    }
    if (subch == 4 || subch == 5) {         /* NV308A image-from-CPU, or NV309E */
        /* NV309E swizzled-surface state. SET_FORMAT (0x0300) does not exist on
         * NV308A, so seeing it identifies the object bound here. */
        if (method == 0x0300) { s_nv309e.fmt = data; s_nv309e.active = 1;
                                s_nv309e.subch = (int)subch;
            { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
                printf("[NV309E] format=0x%08X (log2 %ux%u fmt=0x%X)%c", data,
                       1u << ((data >> 16) & 0xFF), 1u << ((data >> 24) & 0xFF),
                       data & 0xFFFF, 10); }
            return; }
        if (method == 0x0304 && s_nv309e.active && s_nv309e.subch == (int)subch) {
            s_nv309e.offset = data; return; }
        switch (method) {
        case 0x0304: s_gcm2d.point    = data; return;
        case 0x0308: s_gcm2d.size_out = data; return;
        case 0x030C: return;                /* SIZE_IN */
        }
        if (method >= 0x0400) {
            /* COLOR data word (0x0400-0x1FFC, 1792 of them): write into the
             * destination surface. Inline transfers use format Y32 (4 bytes/px,
             * one row per point.y).
             * DMA 0xFEED0000 = local memory, 0xFEED0001 = main memory. */
            u32 idx = (method - 0x0400) >> 2;
            u32 px  = (s_gcm2d.point & 0xFFFF) + idx;
            u32 py  = s_gcm2d.point >> 16;
            u32 dst_pitch = s_gcm2d.pitch >> 16;
            int local = (s_gcm2d.dst_dma != 0xFEED0001u);
            u32 base = cellGcmResolveLocated(local, s_gcm2d.dst_offset);
            { static int _it = 0;
              if (PS3_LOG_FIRST(_it, 6))
                  printf("[GCM2D] inline write dst=0x%08X (off=0x%X dma=0x%X pt=%u,%u pitch=%u) = 0x%08X\n",
                         base + py * dst_pitch + px * 4, s_gcm2d.dst_offset,
                         s_gcm2d.dst_dma, px, py, dst_pitch, data); }
            const u32 at = s_gcm2d.dst_offset + py * dst_pitch + px * 4;
            if (gcm_rect_tiled(local, at, 4, 1)) {
                const u8 word[4] = { (u8)(data >> 24), (u8)(data >> 16), (u8)(data >> 8), (u8)data };
                rsx_tiled_write(&s_gcm_mem, RSX_LOCATION_MAIN, at, word, 4);
                return;
            }
            vm_write32(base + py * dst_pitch + px * 4, data);
            return;
        }
        return;
    }
    /* NV3089 "scaled image from memory" -- the blit PSGL uses to move a texture
     * it has assembled elsewhere into the VRAM the sampler reads. Without it a
     * title's textures stay whatever the destination was before (zero), so
     * geometry renders flat no matter how correct the sampler is.
     *
     * Registers: 0x0184 source DMA, 0x0198 destination surface (the NV3062
     * state above), 0x0300 colour format, 0x0304 operation, 0x0308/0x030C clip
     * point/size, 0x0310/0x0314 out point/size, 0x0318/0x031C ds/dx dt/dy in
     * 20.12 fixed point, 0x0400 in size, 0x0404 (origin<<16)|pitch, 0x0408 in
     * offset, 0x040C in u/v start -- which is also the trigger. */
    if (subch == 6 || subch == 7) {
        switch (method) {
        case 0x0184: s_nv3089.src_dma   = data; return;
        case 0x0198: s_nv3089.dst_surf  = data; return;
        case 0x0300: s_nv3089.fmt       = data; return;
        case 0x0304: s_nv3089.op        = data; return;
        case 0x0308: s_nv3089.clip_pt   = data; return;
        case 0x030C: s_nv3089.clip_sz   = data; return;
        case 0x0310: s_nv3089.out_pt    = data; return;
        case 0x0314: s_nv3089.out_sz    = data; return;
        case 0x0318: s_nv3089.ds_dx     = data; return;
        case 0x031C: s_nv3089.dt_dy     = data; return;
        case 0x0400: s_nv3089.in_sz     = data; return;
        case 0x0404: s_nv3089.in_fmt    = data; return;
        case 0x0408: s_nv3089.in_off    = data; return;
        case 0x040C: s_nv3089.in_uv     = data; nv3089_blit(); return;
        }
        return;
    }
    /* No engine here: log first sightings. */
    /* GCM2D_DBG=<N> raises the cap and adds the data word: the fixed 8 showed
     * only that SOMETHING was unhandled, not enough to implement it. */
    static int warned = 0, wcap = -1;
    if (wcap < 0) { const char* e = getenv("GCM2D_DBG"); wcap = e ? atoi(e) : 8; }
    if (warned < wcap) { warned++;
        printf("[GCM2D-UNH] subch %u method 0x%04X data=0x%08X\n", subch, method, data); }
    if (0)
        printf("[cellGcmSys] FIFO subch %u method 0x%04X (unhandled 2D engine)\n",
               subch, method);
}

/* Present gate for the ticker: a flip is ready once the drain has consumed
 * everything up to put. The guest blocks in its own WaitFlip right after
 * flipping, so the FIFO holds EXACTLY the completed frame -- no guest-side
 * blocking needed (the old spin serialized two vsync-class waits per frame
 * and halved the frame rate). Call AFTER draining. */
int cellGcm_take_flip_pending_synced(void)
{
    if (!s_flip_pending) return 0;
    u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    u32 get = vm_read32(GCM_CONTROL_GUEST_ADDR + 4);
    if (get != put) return 0;   /* frame not fully drained yet */
    s_flip_pending = 0;
    return 1;
}

/* Present every executed flip (cellGcm_set_present_each_flip, off unless the
 * host turns it on).
 *
 * The gate above shows a frame only when the drain has caught up with put.
 * Twisted Metal never lets it: its main thread keeps writing the next scene
 * while this one is drained, a scene is far more than GCM_FIFO_CATCHUP_BYTES,
 * so the walker runs through flip after flip and three to five finished
 * scenes are drawn for each one that reaches the screen (~11 rendered per
 * second, ~3 presented).
 *
 * With the mode on, the walker stops AT each in-FIFO flip, whatever the
 * backlog, and holds there: everything the title queued before the flip has
 * been executed and nothing after it has. The host's present loop takes the
 * flip with cellGcm_take_flip_pending_each() and presents; that releases the
 * walker. Flip status, counters and handlers are untouched -- they are driven
 * from the flip word and the vblank tick as before; only when the picture is
 * shown changes.
 *
 * A host that does not come for the flip (hidden window, backend lost) must
 * not stall the title: the hold gives up after GCM_FLIP_HOLD_MAX_MS and the
 * frame is dropped, as every such frame was before. */
#define GCM_FLIP_HOLD_MAX_MS 250u
static volatile int s_flip_each = 0;
static volatile int s_flip_hold = 0;
static unsigned long long s_flip_hold_since_ms;
static unsigned long long s_flip_each_presented, s_flip_each_coalesced;
static u32 s_flip_each_last_request;

/* Flip snapshots (off unless the host turns it on): the walker keeps its
 * pacing and its get == put present gate untouched, and at each flip it has
 * the live renderer record a copy of the flipped buffer
 * (rsx_live_draw_flip_snapshot). The host presents the newest copy with
 * rsx_live_draw_present_snapshot() instead of the gated present. This is the
 * replacement for stopping the walker at each flip, which showed every frame
 * and broke Twisted Metal's main-memory composite. */
static volatile int s_flip_snapshot = 0;
void cellGcm_set_present_snapshot(int on)
{
    s_flip_snapshot = on ? 1 : 0;
    fprintf(stderr, "[flip-present] flip snapshots: %s\n",
            on ? "ON (a copy of the display buffer at each flip; the walker is not stopped)"
               : "OFF");
    /* Presents now come up to once per flip, between drains: do not park the
     * walker thread on a vblank for each. (LD_PRESENT_INTERVAL overrides.) */
    if (on) rsx_live_draw_set_present_interval(0);
}
static void gcm_flip_snapshot(void)
{
    if (s_flip_snapshot && rsx_live_draw_enabled())
        rsx_live_draw_flip_snapshot(s_current_display_buffer_id);
}

void cellGcm_set_present_each_flip(int on)
{
    s_flip_each = on ? 1 : 0;
    s_flip_hold = 0;
    /* The walker is parked at the flip until the frame is presented, with
     * the title's next commands already queued behind it. A vsynced Present
     * made that park a whole refresh, ten times a second, while the title
     * waited on get/ref for those commands: run82/83 showed geometry read
     * from buffers the title had already reused, and loading took half as
     * long again. Present at once in this mode, so the park lasts only the
     * flush. (LD_PRESENT_INTERVAL still overrides.) */
    if (on) rsx_live_draw_set_present_interval(0);
    fprintf(stderr, "[flip-present] present each executed flip: %s\n",
            on ? "ON (the walker stops at every flip until it is presented)"
               : "OFF (present only when the FIFO is drained to put)");
}

static void gcm_flip_each_count(int presented)
{
    /* Flips the title requested since the last one shown, beyond this one. */
    const u32 req = s_flip_request_count;
    const u32 d = req - s_flip_each_last_request;
    s_flip_each_last_request = req;
    if (presented) s_flip_each_presented++;
    if (d > (presented ? 1u : 0u)) s_flip_each_coalesced += d - (presented ? 1u : 0u);
    if (presented && (s_flip_each_presented == 1ull || (s_flip_each_presented % 600ull) == 0))
        fprintf(stderr, "[flip-present] %llu flips presented, %llu coalesced\n",
                s_flip_each_presented, s_flip_each_coalesced);
}

/* The host's present gate in that mode: 1 = present now. */
int cellGcm_take_flip_pending_each(void)
{
    if (!s_flip_each) return cellGcm_take_flip_pending_synced();
    if (s_flip_hold) {
        s_flip_pending = 0;
        s_flip_hold = 0;         /* releases the walker */
        gcm_flip_each_count(1);
        return 1;
    }
    /* A flip that did not come through the FIFO (immediate SetFlip): the old
     * rule still decides. */
    if (cellGcm_take_flip_pending_synced()) { gcm_flip_each_count(1); return 1; }
    return 0;
}

/* 1 while the walker must stay parked at a flip. */
static int gcm_flip_each_holding(void)
{
    if (!s_flip_hold) return 0;
    const unsigned long long now = ps3_ms_now();
    if (now - s_flip_hold_since_ms < GCM_FLIP_HOLD_MAX_MS) return 1;
    { static u32 n;
      if (PS3_LOG_FIRST(n, 8))
          fprintf(stderr, "[flip-present] flip not presented within %u ms; walker released\n",
                  GCM_FLIP_HOLD_MAX_MS); }
    s_flip_hold = 0;
    gcm_flip_each_count(0);
    return 0;
}

/* ---- fence (SET_REFERENCE) observability ---------------------------------
 * cellGcmFinish waits for ctrl->ref with EQUALITY. On hardware every fence
 * value persists in the register for the RSX-time until the next fence
 * (~a frame), so an equality poll cannot miss it. Our drain consumes a whole
 * backlog in microseconds; publishing only the final value made intermediate
 * fences invisible -- LBP's boot deadlocked with a thread spinning on a fence
 * the counter had already passed (waiting 0x13 while ref climbed 0x51->0x1F4).
 * Queue every fence as it is drained and publish ONE per tick: the GPU work
 * is never throttled (draw/recycle proceed at full speed), only the ref
 * register advances at most one fence per tick, so every value is observable
 * for >= 16 ms, like hardware. (Throttling the DRAIN at fence boundaries
 * instead starved wrap recycles and wedged the backend -- don't.) */
#define GCM_REF_QLEN 4096
static u32 s_ref_q[GCM_REF_QLEN];
static volatile u32 s_ref_qhead = 0, s_ref_qtail = 0;   /* single producer+consumer: the ticker */

/* A JUMP/CALL whose target has no IO mapping must not be taken. Taking one
 * teleports the walker into unmapped space, where it can never reach `put`
 * again: the FIFO silently stops being processed, no fences are published, and
 * a title spinning on ctrl->ref waits forever with no indication why. Tokyo
 * Jungle did exactly this -- get left the 1 MB ring for IO 0x00F00000, which it
 * never mapped, while put sat at 0x604. Stop at the bad word and say so. */
static void gcm_fifo_bad_branch(const char* kind, u32 target, u32 word)
{
    static int n = 0;
    if (PS3_LOG_FIRST(n, 8))
        fprintf(stderr, "[cellGcmSys] FIFO %s to unmapped IO 0x%08X (word 0x%08X) "
                "-- not taken, drain stops here\n", kind, target, word);
}

/* A bad branch nearly always means the walker mis-counted a method batch a few
 * dwords back and is now reading vertex data -- a float 1.0f is 0x3F800000,
 * which decodes as JUMP 0x1F800000. Dump the run-up: the command that consumed
 * the wrong count is in here. */
/* Last words the walker actually consumed, so a bad branch can show the decode
 * chain that led there rather than raw memory around it. */
#define GCM_TRACE_N 64
static u32 s_tr_off[GCM_TRACE_N], s_tr_w[GCM_TRACE_N];
static u32 s_cf_off[8], s_cf_w[8], s_cf_i;   /* last JUMP/CALL words, for GCM_CIRCLE_DUMP */
static u32 s_tr_i = 0;

/* A branch we cannot take leaves the walker pointing at whatever it
 * mis-decoded, and it never recovers -- get freezes for the rest of the
 * run and nothing renders. Resynchronise to `put` instead, the same trade
 * the unmapped-get path already makes: the commands between here and put
 * are lost, but the next frame is written from a clean boundary and the
 * FIFO lives. */
static void gcm_ref_push_at(u32 v, u32 getoff);

/* ---- SPU-built pushbuffers ------------------------------------------------
 * Some titles do not build the RSX command stream on the PPU at all. The
 * Orange Box is one: its libgcm context points at a 64 KB buffer in the
 * binary's own .bss that is never mapped into IO space, because that buffer is
 * where the PPU records draw commands for an SPU to consume. CB.SPU reads it
 * and DMAs the real pushbuffer into mapped main memory, then `put` is set past
 * the end of what it wrote.
 *
 * So libgcm is never told where the stream is, and the walker -- which starts
 * at IO 0 and has no JUMP to follow, because the SPU side did the binding --
 * scans tens of megabytes of unrelated memory, NOPs through the zeros (a zero
 * word is a valid NOP) and dies on the first vertex float it meets.
 *
 * The DMA is the only evidence there is, so record it. Each PUT that lands in
 * a mapped IO range is a candidate pushbuffer; the one that ends just short of
 * `put` is the block the RSX is actually being pointed at. */
#define GCM_SPU_BLK_N 16
static struct { u32 io_start, io_end; } s_spu_blk[GCM_SPU_BLK_N];
static int s_spu_blk_w = 0;

/* EA -> IO through the mapping list (range lookup; the by-ea helper is exact). */
static u32 gcm_ea2io_range(u32 ea, u32* room)
{
    /* Called for every SPU PUT. The table has CELL_GCM_MAX_IO_MAPPINGS slots
     * and a title uses a handful, all below the high-water mark; the first
     * match in slot order is the one a full scan returns. */
    const int n = __atomic_load_n(&s_io_mapping_hw, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++) {
        IoMapping* m = &s_io_mappings[i];
        if (!m->active || !m->size) continue;
        if (ea >= m->ea && ea < m->ea + m->size) {
            if (room) *room = m->ea + m->size - ea;
            return m->io + (ea - m->ea);
        }
    }
    return 0xFFFFFFFFu;
}

void gcm_forget_spu_blocks(void)
{
    memset(s_spu_blk, 0, sizeof s_spu_blk);
    s_spu_blk_w = 0;
}

/* PS3RECOMP_GCM_SPU_PUT_KICK=1 (default off; read once): an SPU transfer that
 * writes the control register's put word wakes the FIFO walker. A title whose
 * SPU jobs advance put by DMA (an SPU-built command stream, rather than
 * libgcm's PPU-side flush) otherwise leaves the walker asleep until its idle
 * wait times out, with new commands already in the buffer. The RSX sees put
 * whoever writes it, so waking on it is what the hardware does. This hook runs
 * after the transfer has landed, so the woken walker reads the new put. */
static int s_spu_put_kick = -1;
static _Atomic unsigned long long s_spu_put_kicks;
static void gcm_walker_wake(void);   /* signals the kick event, if any; below */
static int gcm_spu_put_kick_on(void)
{
    if (s_spu_put_kick < 0) {
        const char* e = getenv("PS3RECOMP_GCM_SPU_PUT_KICK");
        s_spu_put_kick = e && !strcmp(e, "1");
        if (s_spu_put_kick) fprintf(stderr, "[gcm] an SPU DMA over the put word wakes the FIFO walker\n");
    }
    return s_spu_put_kick;
}

void gcm_note_spu_put(u32 ea, u32 size)
{
    /* [ea, ea + size) covers the put word (unsigned: a transfer below it wraps). */
    if (size && GCM_CONTROL_GUEST_ADDR - ea < size && gcm_spu_put_kick_on()) {
        atomic_fetch_add_explicit(&s_spu_put_kicks, 1ull, memory_order_relaxed);
        gcm_walker_wake();
    }
    if (!size || size > 0x40000u) return;
    u32 room = 0;
    u32 io = gcm_ea2io_range(ea, &room);
    if (io == 0xFFFFFFFFu || size > room) return;   /* not in RSX-visible memory */

    /* Coalesce with the previous block when an SPU emits one buffer in several
     * transfers -- otherwise only the last fragment is remembered and the
     * walker still starts in the middle of the stream. */
    int prev = (s_spu_blk_w + GCM_SPU_BLK_N - 1) % GCM_SPU_BLK_N;
    if (s_spu_blk[prev].io_end == io) { s_spu_blk[prev].io_end = io + size; return; }

    s_spu_blk[s_spu_blk_w].io_start = io;
    s_spu_blk[s_spu_blk_w].io_end   = io + size;
    s_spu_blk_w = (s_spu_blk_w + 1) % GCM_SPU_BLK_N;
}

/* The recorded block the RSX is being pointed at, or 0xFFFFFFFF.
 *
 * `put` sits at or just past the end of the block the title wants executed --
 * the gap is whatever libgcm appended after the SPU's data, a fence and its
 * argument in this title's case. Require the block to END within a small window
 * before `put` and to START before it, so an older double-buffered block (the
 * SPU alternates between two) is not chosen over the current one. */
static u32 gcm_spu_block_for_put(u32 put)
{
    u32 best = 0xFFFFFFFFu, best_end = 0;
    for (int i = 0; i < GCM_SPU_BLK_N; i++) {
        u32 s = s_spu_blk[i].io_start, e = s_spu_blk[i].io_end;
        if (!e || s >= put || e > put) continue;
        if (put - e > 0x40u) continue;              /* too far back to be current */
        if (e >= best_end) { best_end = e; best = s; }
    }
    return best;
}

/* A resync jumps `get` straight to `put`, which is what keeps the FIFO alive
 * when the walker cannot make progress -- but everything in between is
 * dropped, and if a SET_REFERENCE is in there the cellGcmFinish waiting on it
 * never wakes. Tokyo Jungle lost exactly one that way: two fences in the ring
 * (arg 0 at io 0x09A0, arg 1 at io 0x19E8), the walker parked before the
 * second, and the resync to put=0x19F0 stepped straight over it -- ref stayed
 * 0 while the title spun for ref==1 forever.
 *
 * Dropping DRAWS on a resync is survivable: a frame is lost. Dropping a FENCE
 * is not, it deadlocks the title. Sweep the skipped range first. */
static void gcm_fifo_resync_why(const char* why, u32* getoff, u32 put)
{
    static int n = 0;
    if (PS3_LOG_FIRST(n, 8))
        fprintf(stderr, "[cellGcmSys] FIFO resync (%s) 0x%08X -> put 0x%08X\n",
                why, *getoff, put);
    /* If an SPU DMA'd a pushbuffer that ends just short of `put`, that is the
     * stream the RSX is being pointed at -- land at its START and walk it,
     * instead of landing on `put` and skipping it. Resyncing to `put` keeps the
     * FIFO alive but drops every command in between, and SET_BEGIN_END is one
     * of them: the draws still arrive, with no primitive type, and are dropped
     * by the backend as prim=0. */
    u32 land = gcm_spu_block_for_put(put);
    if (land == 0xFFFFFFFFu) land = put;
    else { static int b = 0; if (PS3_LOG_FIRST(b, 8))
        fprintf(stderr, "[cellGcmSys] resync landing on SPU pushbuffer "
                "0x%08X (put 0x%08X) instead of skipping to put\n", land, put); }

    /* Sweep only the range still being skipped; the walker will consume the
     * fences inside the block itself, and pushing them here too would publish
     * every one twice. */
    u32 from = (*getoff <= land) ? *getoff : s_last_ring_off;
    if (from < land) {
        unsigned rescued = 0;
        for (u32 io = from; io + 8 <= land; io += 4) {
            u32 ea = gcm_io2ea(io); if (!ea) continue;
            u32 w = vm_read32(ea);
            /* A flip marker skipped here will never be reached: count it, or
             * every flip after it waits for the drain forever. */
            if ((w & 0xFFFFFF00u) == GCM_FLIP_MARKER &&
                s_fifo_flips_reached != s_fifo_flips_queued) { s_fifo_flips_reached++; continue; }
            if ((w >> 29) != 0 || (w & 0x1FFCu) != 0x0050u) continue;
            u32 dea = gcm_io2ea(io + 4); if (!dea) continue;
            gcm_ref_push_at(vm_read32(dea), io);
            rescued++;
        }
        /* Fences are not the only sync writes a title waits on. Walk the
         * skipped range as a command stream (each header and its data; NOPs,
         * flip markers and self-JUMP parks stepped over, forward JUMPs inside the range
         * followed; stopping at anything else that is not a method header) and
         * replay the label releases in it as well: NV406E SEMAPHORE_RELEASE
         * (0x6C, at the offset 0x64 set) and the NV4097 back-end and
         * texture-read releases (0x1D70/0x1D74 at the 0x1D6C offset, in the
         * 0x01A4 context), the latter through rsx_process_method so they land
         * exactly where the walker would have written them. inFAMOUS 2 waits
         * on a 0x1D74 release from an SPU-filled command block; a resync that
         * skipped it left the title waiting for the rest of the run. Draws in
         * the range are still lost. */
        static rsx_state s_resync_state;   /* the sync methods do not touch it */
        unsigned labels = 0;
        for (u32 io = from; io + 4 <= land; ) {
            const u32 ea = gcm_io2ea(io); if (!ea) break;
            const u32 w = vm_read32(ea), type = w >> 29;
            if (w == 0 || (w & 0xFFFFFF00u) == GCM_FLIP_MARKER) { io += 4; continue; }   /* NOP, flip (counted above) */
            if ((w & 0xE0000003u) == 0x20000000u || (w & 3u) == 1u) {   /* JUMP */
                const u32 tgt = ((w & 3u) == 1u) ? (w & ~3u) : (w & 0x1FFFFFFCu);
                if (tgt == io) { io += 4; continue; }   /* a park */
                if (tgt > io && tgt < land) { io = tgt; continue; }
                break;
            }
            if (type != 0 && type != 2) break;          /* CALL, RETURN, or not a header */
            const u32 count = (w >> 18) & 0x7FFu, method = w & 0x1FFCu, subch = (w >> 13) & 7u;
            if (!count || io + 4 + count * 4 > land) break;
            for (u32 i = 0; i < count; i++) {
                const u32 dea = gcm_io2ea(io + 4 + i * 4); if (!dea) break;
                const u32 m = (type == 0) ? method + i * 4 : method, v = vm_read32(dea);
                if (subch != 0) continue;
                if (m == 0x64u) s_sema_offset = v;
                else if (m == 0x6Cu) {
                    atomic_thread_fence(memory_order_release);
                    vm_write32(GCM_LABEL_GUEST_BASE + (s_sema_offset & 0xFFFFu), v);
                    labels++;
                } else if (m == 0x01A4u || m == 0x1D6Cu || m == 0x1D70u || m == 0x1D74u) {
                    rsx_process_method(&s_resync_state, m, v);
                    labels += (m == 0x1D70u || m == 0x1D74u);
                }
            }
            io += 4 + count * 4;
        }
        if (rescued || labels) { static int m = 0; if (PS3_LOG_FIRST(m, 8))
            fprintf(stderr, "[cellGcmSys] resync rescued %u fence(s) and %u label"
                    " write(s) from 0x%08X..0x%08X\n", rescued, labels, from, land); }
    }
    *getoff = land;
}

static void gcm_fifo_dump_around(u32 getoff)
{
    /* Only ever called on a recovery (bad branch, stuck get), and capped, so
     * it no longer hides behind GCM_RECDBG: the words the walker stopped on
     * are the one thing a run that wedged once in three can still tell us,
     * and GCM_RECDBG is far too loud to leave on for a 15-minute run. */
    static int d = 0;
    if (!PS3_LOG_FIRST(d, 3)) return;
    for (u32 t = 0; t < GCM_TRACE_N; t++) {
        u32 k = (s_tr_i + t) % GCM_TRACE_N;
        if (!s_tr_w[k]) continue;
        u32 w = s_tr_w[k];
        fprintf(stderr, "[FIFOSTEP] io=%08X w=%08X  type=%u method=0x%04X count=%u\n",
                s_tr_off[k], w, w >> 29, w & 0x1FFCu, (w >> 18) & 0x7FFu);
    }
    for (int k = -20; k <= 2; k++) {
        u32 io = getoff + (u32)(k * 4);
        u32 ea = gcm_io2ea(io);
        if (!ea) continue;
        fprintf(stderr, "[FIFODUMP] %+3d io=%08X w=%08X%s\n",
                k, io, vm_read32(ea), k ? "" : "   <-- bad word");
    }
}


static void gcm_ref_push_at(u32 v, u32 getoff)
{
    { static int _d = -1; if (_d < 0) _d = getenv("GCM_REFLOG") ? 1 : 0;
      if (_d) fprintf(stderr, "[refq] drained fence 0x%X at getoff=%08X\n", v, getoff); }
    u32 t = s_ref_qtail;
    if (t - s_ref_qhead >= GCM_REF_QLEN) {   /* overflow: drop oldest (keeps liveness) */
        s_ref_qhead++;
        static int _o = 0;
        if (PS3_LOG_FIRST(_o, 4)) fprintf(stderr, "[cellGcmSys] fence queue overflow -- oldest dropped\n");
    }
    s_ref_q[t % GCM_REF_QLEN] = v;
    s_ref_qtail = t + 1;
}

/* Global fence-publication counter: lets the lwmutex convoy trace correlate a
 * long lock hold with the number of paced fence publications inside it (the
 * 200us pacing x hundreds of one-ahead fences = the ~156ms holds). */
volatile long long g_gcm_ref_pub_count = 0;
/* Absolute microseconds from the QPC hardware counter -- the SAME origin in every
 * translation unit, so two probes in different files can be compared directly.
 * That is the whole point: every wrong conclusion about this stall came from
 * comparing orderings instead of times. */
unsigned long long ps3_qpc_us(void)
{
    static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return (unsigned long long)(n.QuadPart / (f.QuadPart / 1000000));
}

static void gcm_ref_publish_one(void)
{
    u32 h = s_ref_qhead;
    if (h == s_ref_qtail) return;
    vm_write32(GCM_CONTROL_GUEST_ADDR + 8, s_ref_q[h % GCM_REF_QLEN]);
    /* stderr, deliberately: [DRAIN] uses printf and stdout is block-buffered
     * when redirected, so its interleaving with an stderr probe is not a
     * timeline. Same stream = same ordering. */
    { static int _rd = -1; if (_rd < 0) _rd = getenv("GCM_REFPUB") ? 1 : 0;
      if (_rd) { static unsigned long _n = 0; if (++_n <= 24)
        fprintf(stderr, "[refpub] t=%lluus #%lu wrote 0x%08X -> readback 0x%08X\n", ps3_qpc_us(), _n,
                s_ref_q[h % GCM_REF_QLEN], vm_read32(GCM_CONTROL_GUEST_ADDR + 8)); } }
    s_ref_qhead = h + 1;
    g_gcm_ref_pub_count++;
}

/* Read-driven fence publication. cellGcmFinish / FIFO-space waits spin-read the
 * ref register (GCM_CONTROL+8). The 60 Hz present-thread ticker publishes only
 * one queued fence per frame, so when present overruns during heavy boot load
 * the tick rate -- and thus fence publication -- collapses and an equality-
 * waiter stalls seconds per fence (the [finspin] boot crawl; the game is not
 * deadlocked, just starved). Let the spinning reader drive publication too:
 * this is called from vm_read32 on each ref read, advancing one queued fence,
 * globally paced to at most one per millisecond so every value stays visible
 * >= 1 ms to any equality-waiter (no skip-past). Decoupled from present, so a
 * wait makes progress even when the ticker is starved. Idempotent + additive:
 * it only ever publishes fences the ticker would eventually publish anyway. */
/* Serializes the FIFO walker between the 60 Hz present thread and the
 * poll-path below. TryAcquire on the poll path avoids re-entrancy (the walker
 * itself performs guest reads) and never blocks a spinning game thread. */
static SRWLOCK s_gcm_fifo_lock = SRWLOCK_INIT;
static void gcm_rsx_process_fifo_unlocked(void);

/* Kick event: a game thread whose fence wait finds the queue DRY signals the
 * present thread to run the FIFO walker NOW instead of on its next 16 ms
 * tick. A movie frame issues ~46 one-ahead cellGcmFinish waits; paying a
 * 16 ms tick per fence was ~0.75 s/frame (the 2 FPS intro). The walker (and
 * the D3D12 backend it feeds) stays on the present thread -- running it from
 * the polling game thread killed the process silently. */
static HANDLE s_gcm_kick_ev = NULL;
/* The wake for the put kicks, published once the kick event exists. Going
 * through a pointer keeps SetEvent out of gcm_note_spu_put, which the SPU DMA
 * hook makes reachable in every program that links this file: a walker
 * fixture that never waits on the event (and links no event implementation)
 * then needs nothing new. */
static void gcm_walker_wake_event(void) { SetEvent(s_gcm_kick_ev); }
static void (*s_gcm_walker_wake_fn)(void);
void* cellGcm_fifo_kick_event(void)
{
    if (!s_gcm_kick_ev) {
        s_gcm_kick_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (s_gcm_kick_ev) __atomic_store_n(&s_gcm_walker_wake_fn, gcm_walker_wake_event, __ATOMIC_RELEASE);
    }
    return (void*)s_gcm_kick_ev;
}
/* Wake the walker's idle wait, if anything waits on the kick event. */
static void gcm_walker_wake(void)
{
    void (*wake)(void) = __atomic_load_n(&s_gcm_walker_wake_fn, __ATOMIC_ACQUIRE);
    if (wake) wake();
}

/* PS3RECOMP_GCM_PPU_PUT_KICK=1 (default off; read once): a PPU store to the
 * control register's put word wakes the FIFO walker. libgcm's flush is inlined
 * into the title, so a plain store of put is the only sign that commands are
 * ready; without a wake the walker sleeps out its idle wait first. The RSX
 * sees put whoever writes it. The runtime's out-of-line vm_write32 calls this
 * after the store has landed, for every 32-bit guest store to the word;
 * lifted code's inline stores leave that word to it. */
static int s_ppu_put_kick = -1;
static _Atomic unsigned long long s_ppu_put_kicks;
void cellGcm_put_on_store(void)
{
    if (s_ppu_put_kick < 0) {
        const char* e = getenv("PS3RECOMP_GCM_PPU_PUT_KICK");
        s_ppu_put_kick = e && !strcmp(e, "1");
        if (s_ppu_put_kick) fprintf(stderr, "[gcm] a PPU store of the put word wakes the FIFO walker\n");
    }
    if (!s_ppu_put_kick) return;
    atomic_fetch_add_explicit(&s_ppu_put_kicks, 1ull, memory_order_relaxed);
    gcm_walker_wake();
}

/* The present thread's idle wait. It used to be a flat Sleep(4), which meant
 * the kick above was created, signalled -- and waited on by nobody, so a
 * starved guest still paid the full tick. Waiting here instead costs nothing
 * when no one kicks (the timeout is the old sleep) and drains immediately when
 * someone does. */
void cellGcm_fifo_kick_wait(unsigned ms)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("GCM_FIFO_KICK"); on = (e && *e == '0') ? 0 : 1; }
    HANDLE ev = on ? (HANDLE)cellGcm_fifo_kick_event() : NULL;
    if (ev) WaitForSingleObject(ev, ms);
    else    Sleep(ms);
}


/* Serializes fence publication between the present ticker and every guest
 * thread poll-reading the ref register (REFPOLL default-on made this path
 * multi-threaded; the SPSC queue head raced and publication order broke --
 * boot froze with all threads parked on fences that were never published in
 * order). TryAcquire: a contended poll just reads the current ref. */
static SRWLOCK s_ref_pub_lock = SRWLOCK_INIT;

void cellGcm_ref_on_poll(void)
{
    /* Pace: leave each published value observable for >= ~200us of spins
     * (equality-waiters at any poll rate see every value; still ~5000/s so
     * loading's fence storms clear in seconds, not minutes). */
    static LARGE_INTEGER s_freq;
    static volatile LONGLONG s_last_pub;
    if (!TryAcquireSRWLockExclusive(&s_ref_pub_lock))
        return;
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    LONGLONG min_gap = s_freq.QuadPart / 5000;          /* ~200us */
    int dry = 0;
    if (now.QuadPart - s_last_pub >= min_gap) {
        gcm_ref_publish_one();
        s_last_pub = now.QuadPart;
        dry = (s_ref_qhead == s_ref_qtail);
    }
    ReleaseSRWLockExclusive(&s_ref_pub_lock);
    if (dry && s_gcm_kick_ev)
        SetEvent(s_gcm_kick_ev);       /* dry: ask the present thread to walk */
}

static uint64_t s_ft_sema_t0;          /* PS3_FTRACE: when the walker began waiting on the current acquire */
static uint64_t s_tr_sema_t0;          /* PS3RECOMP_TRACE: the same */
static unsigned long long s_sema_bound_t0;   /* GCM_SEMA_ACQUIRE_MS: the same, 0 = not waiting */

/* Where the walker is in the title's own command stream: its fetch offset, or,
 * inside a CALL, the offset it returns to. The published `get` cannot answer
 * that: it is written at a JUMP and at the end of a pass, and a pass that ends
 * inside a called list (an Edge geometry segment in main memory, parked on a
 * hole) leaves it there. A title-side wait that must know which of its
 * segments the RSX is still in reads this. Racy by nature, like `get`. */
u32 cellGcm_fifo_walker_offset(void)
{
    const u32 c = s_fifo_calloff;
    return c ? c : s_fifo_getoff;
}

/* RSX_WALKER_PROF=<file>: an in-process sampling profile of the FIFO walker
 * thread, for hosts where an external sampler cannot attach. Once
 * RSX_WALKER_PROF_TRIGGER=<file> exists (immediately when unset), a sampler
 * thread signals the walker every millisecond for RSX_WALKER_PROF_SECONDS
 * (default 10); the handler records the interrupted pc and the frame-pointer
 * chain. The file gets one sample per line, innermost first: addresses in
 * the main image relative to it, for symbolizing offline; addresses in other
 * images as @symbol. The profiled thread is the first one to drain the FIFO.
 * Diagnostic only, off unless RSX_WALKER_PROF is set; macOS arm64. While it
 * samples, the walker takes a SIGPROF every millisecond (SA_RESTART). */
#if defined(__APPLE__) && defined(__aarch64__)
#include <signal.h>
#include <pthread.h>
#include <sys/ucontext.h>
#include <mach-o/dyld.h>
#include <dlfcn.h>
enum { WPROF_MAX = 120000, WPROF_DEPTH = 32 };
static uintptr_t (*s_wprof_buf)[WPROF_DEPTH];
static unsigned char* s_wprof_len;
static atomic_int s_wprof_n;
static pthread_t s_wprof_target;
static atomic_int s_wprof_state;     /* 0 unset, 1 armed, 2 done */
static uintptr_t s_wprof_lo, s_wprof_hi;
static void wprof_handler(int sig, siginfo_t* si, void* ctx)
{
    (void)sig; (void)si;
    const int i = atomic_load_explicit(&s_wprof_n, memory_order_relaxed);
    if (i >= WPROF_MAX || !s_wprof_buf) return;
    const ucontext_t* uc = (const ucontext_t*)ctx;
    uintptr_t* o = s_wprof_buf[i];
    unsigned d = 0;
    o[d++] = (uintptr_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(uc->uc_mcontext->__ss);
    while (d < WPROF_DEPTH && fp >= s_wprof_lo && fp + 16 <= s_wprof_hi && !(fp & 7u)) {
        const uintptr_t next = ((const uintptr_t*)fp)[0], ret = ((const uintptr_t*)fp)[1];
        if (!ret) break;
        o[d++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    s_wprof_len[i] = (unsigned char)d;
    /* Release: the writer reads this sample's frames after it sees the count. */
    atomic_store_explicit(&s_wprof_n, i + 1, memory_order_release);
}
static void* wprof_thread(void* arg)
{
    (void)arg;
    const char* out = getenv("RSX_WALKER_PROF");
    const char* trig = getenv("RSX_WALKER_PROF_TRIGGER");
    const char* secs_e = getenv("RSX_WALKER_PROF_SECONDS");
    const int secs = secs_e && atoi(secs_e) > 0 ? atoi(secs_e) : 10;
    struct timespec poll = {0, 100000000}, tick = {0, 1000000};
    while (trig && *trig && access(trig, F_OK) != 0) nanosleep(&poll, NULL);
    void* top = pthread_get_stackaddr_np(s_wprof_target);
    const size_t size = pthread_get_stacksize_np(s_wprof_target);
    s_wprof_hi = (uintptr_t)top; s_wprof_lo = (uintptr_t)top - size;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = wprof_handler; sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);
    fprintf(stderr, "[walker prof] sampling for %d s\n", secs);
    const u64 deadline = get_timestamp_ns() + (u64)secs * 1000000000ULL;
    do {
        pthread_kill(s_wprof_target, SIGPROF);
        nanosleep(&tick, NULL);
    } while (atomic_load(&s_wprof_n) < WPROF_MAX &&
             get_timestamp_ns() < deadline);
    nanosleep(&poll, NULL);
    const int n = atomic_load_explicit(&s_wprof_n, memory_order_acquire);
    FILE* f = fopen(out, "w");
    if (f) {
        const intptr_t slide = _dyld_get_image_vmaddr_slide(0);
        fprintf(f, "# walker samples %d slide 0x%llx image %s\n", n, (unsigned long long)slide,
                _dyld_get_image_name(0));
        /* Addresses outside the main image (system frameworks) are named
         * here with dladdr, since only this process knows where they are. */
        const struct mach_header* mh = _dyld_get_image_header(0);
        Dl_info self_info; uintptr_t self_lo = 0;
        if (dladdr(mh, &self_info)) self_lo = (uintptr_t)self_info.dli_fbase;
        for (int i = 0; i < n; i++) {
            for (unsigned d = 0; d < s_wprof_len[i]; d++) {
                const uintptr_t pc = s_wprof_buf[i][d];
                Dl_info info;
                if (dladdr((const void*)pc, &info) && (uintptr_t)info.dli_fbase != self_lo && info.dli_sname)
                    fprintf(f, "%s@%s", d ? " " : "", info.dli_sname);
                else
                    fprintf(f, "%s%llx", d ? " " : "", (unsigned long long)(pc - (uintptr_t)slide));
            }
            fputc('\n', f);
        }
        fclose(f);
    }
    fprintf(stderr, "[walker prof] %d samples -> %s\n", n, out ? out : "(none)");
    atomic_store(&s_wprof_state, 2);
    return NULL;
}
static void wprof_note_walker(void)
{
    if (atomic_load_explicit(&s_wprof_state, memory_order_relaxed) != 0) return;
    /* One caller arms it; that thread is the one sampled. */
    int unset = 0;
    if (!atomic_compare_exchange_strong(&s_wprof_state, &unset, 1)) return;
    const char* out = getenv("RSX_WALKER_PROF");
    if (!out || !*out) { atomic_store(&s_wprof_state, 2); return; }
    s_wprof_buf = calloc(WPROF_MAX, sizeof *s_wprof_buf);
    s_wprof_len = calloc(WPROF_MAX, 1);
    if (!s_wprof_buf || !s_wprof_len) { atomic_store(&s_wprof_state, 2); return; }
    s_wprof_target = pthread_self();
    pthread_t t;
    if (pthread_create(&t, NULL, wprof_thread, NULL) != 0) {
        fprintf(stderr, "[walker prof] sampler thread not started\n");
        atomic_store(&s_wprof_state, 2);
        return;
    }
    pthread_detach(t);
}
#else
static void wprof_note_walker(void) {}
#endif

/* Host thread that last walked the FIFO, for PS3_SAMPLE_DRAIN. */
volatile unsigned long g_gcm_drain_tid;

/* PS3RECOMP_TRACE: a pass that ends caught up with `put`, or on a self-JUMP
 * park, starts a wait for the guest's next `put`; the first later pass that
 * moves `get` ends it where that pass began. Passes run on whichever thread
 * calls the walker, so the wait is an async span, not a nested one. */
static uint64_t s_tr_put_t0;
static u32 s_tr_put_get;
static int s_tr_parked;       /* set by the walker: this pass stopped on a park */

static void gcm_tr_pass(uint64_t t0, u32 get0)
{
    const uint64_t t1 = ps3_trace_now();
    const u32 get = s_fifo_getoff, put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    ps3_trace_span(PS3_TR_RSX_DRAIN, t0, t1, get0, get);
    if (s_tr_put_t0 && get != get0) {
        ps3_trace_span(PS3_TR_RSX_PUT_WAIT, s_tr_put_t0, t0, s_tr_put_get, put);
        s_tr_put_t0 = 0;
    }
    if (!s_tr_put_t0 && (get == put || s_tr_parked)) { s_tr_put_t0 = t1; s_tr_put_get = get; }
    s_tr_parked = 0;
}

void cellGcm_rsx_process_fifo(void)
{
    /* Parked at a flip the host has not presented yet (present-each-flip):
     * executing on would start the next scene over the picture about to be
     * shown. */
    if (s_flip_each && gcm_flip_each_holding()) return;
    wprof_note_walker();
    g_gcm_drain_tid = GetCurrentThreadId();
    const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    AcquireSRWLockExclusive(&s_gcm_fifo_lock);
    gcm_report_clock* rc = gcm_report_clock_get();
    if (rc->scale < 1.0) gcm_report_clock_drain_begin(rc, get_timestamp_ns());
    const uint64_t tr_t0 = ps3_trace_begin();
    if (tr_t0) {
        ps3_trace_thread_name_default("rsx walker");
        const u32 tr_get0 = s_fifo_getoff;
        gcm_rsx_process_fifo_unlocked();
        gcm_tr_pass(tr_t0, tr_get0);
    } else {
        gcm_rsx_process_fifo_unlocked();
    }
    if (rc->scale < 1.0) gcm_report_clock_drain_end(rc, get_timestamp_ns());
    ReleaseSRWLockExclusive(&s_gcm_fifo_lock);
    if (ft_t0) {
        const uint64_t t1 = ps3_ft_now();
        if (t1 - ft_t0 >= ps3_ft_min_ns())
            ps3_ft_span(PS3_FT_DRAIN, 0, s_ft_sema_t0 ? 1u : 0u, 0, ft_t0, t1);
    }
    if (s_flip_pacing != 0) gcm_flip_adaptive_poll();
}

/* The methods rsx_process_method acts on beyond its own rsx_state: the notify
 * and semaphore DMA contexts, the notify write, the back-end label offset and
 * label writes, and SET_REFERENCE (g_rsx_last_reference). Everything else only
 * updates state for a vtable backend. */
static int gcm_legacy_method_has_effect(u32 m)
{
    switch (m) {
    case 0x0050u: case 0x0104u: case 0x0180u: case 0x01A4u:
    case 0x1D6Cu: case 0x1D70u: case 0x1D74u:
        return 1;
    default:
        return 0;
    }
}

/* GCM_GET_EQ_PUT=1: see where get is published at the end of a pass. */
static int gcm_get_eq_put(void)
{
    static int eq = -1;
    if (eq < 0) { const char* e = getenv("GCM_GET_EQ_PUT"); eq = e ? atoi(e) : 0; }
    return eq;
}

/* Any per-word FIFO switch set, or a mirrored draw engine on. Read once per
 * drain: the walker hands every data word through these checks, a million a
 * second in God of War HD gameplay, and it used to test each switch on its
 * own for every word. */
static int gcm_word_diag(void)
{
    static int on = -1;
    if (on < 0)
        on = (getenv("GCM_SUBCH7") || getenv("GCM_OBJDBG") || getenv("GCM_SUBCH_GATE") || getenv("GCM_WORD_STATS") ||
              getenv("GCM_VAL_WATCH") || getenv("GCM_METHOD_HIST") || getenv("RSX_LIVE_FEED_DBG") ||
              rsx_live_draw_enabled() || rsx_draw_engine_enabled()) ? 1 : 0;
    return on;
}

/* One data word for the 3D engine, plus the methods whose answer the walker
 * writes itself. `end_off`: the IO offset just past the command the word
 * belongs to. */
static void gcm_3d_method(rsx_state* st, u32 m, u32 v, int legacy_state_live, u32 end_off)
{
    extern u32 g_rsx_last_reference;
    /* NV4097 back-end write / texture-read semaphore release: the label lands
     * inside rsx_process_method, so publish `get` past the command first, as
     * for NV406E RELEASE. */
    if ((m == 0x1D70u || m == 0x1D74u) && !gcm_get_eq_put())
        vm_write32(GCM_CONTROL_GUEST_ADDR + 4, end_off);
    /* #466: rsx_state feeds only the legacy vtable backend. With the draw
     * engine up and no vtable registered, the state it builds is never read,
     * so only the methods with effects outside it are worth handing over.
     * The gate lives here rather than at the call sites because #554 funnelled
     * every 3D method through this function -- there are two callers, and a
     * gate at one of them only would be a silent half-measure. */
    if (legacy_state_live || gcm_legacy_method_has_effect(m))
        rsx_process_method(st, m, v);
    /* NV406E_SET_REFERENCE: queue the fence value for PACED
     * publication (gcm_ref_publish below) instead of letting a
     * later fence in the same batch overwrite it. */
    if (m == 0x50) gcm_ref_push_at(g_rsx_last_reference, s_fifo_getoff);
    /* NV4097_GET_REPORT: (type << 24) | offset into the report
     * area. Sample counts are not measured, so a ZPASS query
     * reports "visible" -- the conservative answer; reading 0
     * tells the title every queried object is occluded. */
    if (m == 0x1A8) s_report_dma = v;
    if (m == 0x1800) {
        const u32 off = v & 0xFFFFFFu, idx = off / 16u;
        const u32 val = (v >> 24) == 1u ? 0xFFFFu : 0u;
        const u64 ts = gcm_report_timestamp();
        const int main_mem = s_report_dma == 0xFEED0001u || s_report_dma == 0xBAD68000u;
        { static int rn = 0; if (PS3_LOG_FIRST(rn, 6)) printf("[GET_REPORT] type=%u off=0x%X dma=0x%08X%c", v >> 24, off, s_report_dma, 10); }
        if (main_mem) {
            /* CellGcmReportData, big-endian: u64 timer, u32 value, u32 padding. */
            const u32 rea = gcm_io2ea(off);
            if (rea) {
                vm_write32(rea, (u32)(ts >> 32));
                vm_write32(rea + 4u, (u32)ts);
                vm_write32(rea + 8u, val);
                vm_write32(rea + 12u, 0u);
            } else { static int un = 0; if (PS3_LOG_FIRST(un, 4)) printf("[GET_REPORT] main-memory offset 0x%X is not IO-mapped%c", off, 10); }
        } else if (idx < CELL_GCM_MAX_REPORT_COUNT) {
            s_report_data[idx].timestamp = ts;
            s_report_data[idx].value = val;
        }
    }
}


/* GCM_REPORT_SPU_HOLD_MS=<ms> (off by default): a GET_REPORT waits, up to <ms>,
 * while SPU tasks that work in signal-driven rounds are in one
 * (spu_taskset_round_busy). The real RSX spends a frame's time drawing between
 * two reports; this walker spends none, so a title that turns reports into
 * task signals can signal the next round while the last one runs, and a
 * signal sent to a task that is still busy is taken by whatever wait it
 * reaches next. God of War: Ascension's RsxSync posts post-process batch N+1
 * on the next report, and the batch's signal ended batch N's barrier waits:
 * the tasks then waited for a batch that had already been signalled, and the
 * RSX waited for their label. Like an ACQUIRE, a held report stops the drain
 * pass without consuming the method, and the next pass looks again.
 * After arnaldolima1/gow-ascension-pc (ps3kit patch 0029). */
static int gcm_report_hold(void)
{
    static int ms = -1;
    if (ms < 0) { const char* e = getenv("GCM_REPORT_SPU_HOLD_MS"); ms = e ? atoi(e) : 0; }
    if (ms <= 0) return 0;
    extern int spu_taskset_round_busy(uint32_t*, uint32_t*);
    extern unsigned long long ps3_ms_now(void);
    static u32 h_off; static unsigned long long h_t0; static unsigned h_n, h_gaveup;
    uint32_t ts = 0, tid = 0;
    const int busy = spu_taskset_round_busy(&ts, &tid);
    const unsigned long long now = ps3_ms_now();
    if (busy && (!h_t0 || h_off != s_fifo_getoff)) { h_off = s_fifo_getoff; h_t0 = now; h_n++; }
    if (busy && now - h_t0 < (unsigned long long)ms) return 1;
    if (h_t0 && h_off == s_fifo_getoff) {
        const int gave_up = busy != 0;
        h_gaveup += (unsigned)gave_up;
        static int ln = 0;
        if (gave_up || PS3_LOG_FIRST(ln, 16))
            fprintf(stderr, "[report-hold] #%u get=0x%08X held %llu ms%s (%u given up so far)\n",
                    h_n, s_fifo_getoff, now - h_t0,
                    gave_up ? ", gave up with a task still busy" : "", h_gaveup);
        if (gave_up)
            fprintf(stderr, "[report-hold]   busy: %d, first taskset 0x%08X task %u\n", busy, ts, tid);
    }
    h_t0 = 0;
    return 0;
}

/* The diagnostic switches below are tested on every drain pass, and GCM_RECDBG
 * on every semaphore method. getenv walks the whole environment and showed in
 * RSX-thread profiles, so each is read once and cached, like the other knobs. */
static void gcm_rsx_process_fifo_unlocked(void)
{
    { static unsigned _n = 0; static unsigned long long _t0 = 0;
      extern unsigned long long ps3_ms_now(void);
      _n++;
      static int rate = -1;
      if (rate < 0) rate = getenv("GCM_RATE") ? 1 : 0;
      if (rate) {
          unsigned long long now = ps3_ms_now();
          if (_t0 == 0) _t0 = now;
          if (now - _t0 >= 2000) {
              fprintf(stderr, "[RATE] drains/sec=%.0f\n", _n * 1000.0 / (now - _t0));
              _n = 0; _t0 = now;
          }
      } }
    static rsx_state s_state;
    static int  s_inited = 0;
    extern u32 g_rsx_last_reference;

    /* A statically-linked libgcm (PS3 firmware modules -- ps1_netemu) never calls
     * cellGcmSetupContext, so there is no CellGcmContextData EA to gate on: it gets
     * its ring through sys_rsx_context_allocate instead. The walk below only needs
     * `put` and the IO table, both of which the syscall layer fills; the one part
     * that does read the context (the ring-recycle heuristic) is separately guarded
     * by s_gcm_ctx_out_ea, which stays 0 on that path. */
    if (!s_gcm_context_ea && !s_gcm_syscall_mode) return;
    if (!s_inited) { rsx_state_init(&s_state); s_inited = 1; }
    const int wdiag = gcm_word_diag();
    /* rsx_state feeds only the legacy vtable backend. With the draw engine
     * up and no vtable registered, the state it builds is never read, and the
     * only methods worth handing it are the ones with effects outside it
     * (gcm_legacy_method_has_effect). RSX_TRACE still sees every method. */
    static int s_rsx_trace = -1;
    if (s_rsx_trace < 0) s_rsx_trace = getenv("RSX_TRACE") ? 1 : 0;
    const int legacy_state_live = rsx_get_backend() != NULL || !rsx_draw_engine_enabled() ||
                                  s_rsx_trace;


    /* Walk the FIFO exactly like the RSX: chase the guest-written `put` (an IO
     * offset in the control register), decoding method headers and following
     * JUMP/CALL/RET control words. The old linear drain copied context->current
     * onward and treated a JUMP as end-of-buffer -- fine for titles that write
     * one flat ring (cellmark), but PSL1GHT/Tiny3D immediately JUMPs into its
     * own command ring, so everything after the jump (including the reference
     * writes its waits spin on) silently never executed. */
    u32 put = vm_read32(GCM_CONTROL_GUEST_ADDR + 0);
    /* The words behind `put` were stored by another thread (the title, or the
     * recycle below) before it stored `put`. On x86 the hardware keeps loads
     * in order; on arm64 it does not, so without an acquire here the ring
     * word can be fetched before `put` was and come back stale -- the walker
     * then runs off the end of the previous frame's bytes until it meets a
     * word that is not a command, and parks there forever. */
    atomic_thread_fence(memory_order_acquire);
    if (put != s_put_seen[0]) {
        memmove(s_put_seen + 1, s_put_seen, sizeof s_put_seen - sizeof *s_put_seen);
        s_put_seen[0] = put;
    }

    /* GCM_CTXDBG=1: which context the title is actually driving. Ours is written
     * once at init; if the title repoints gCellGcmCurrentContext at a buffer of
     * its own, every field below moves with it and the FIFO the runtime walks
     * stops being the one the title fills. Reported on change, not per tick. */
    static int s_ctxdbg = -1;
    if (s_ctxdbg < 0) s_ctxdbg = getenv("GCM_CTXDBG") ? 1 : 0;
    if (s_ctxdbg && s_gcm_ctx_out_ea) {
        static u32 last_ptr = 0xFFFFFFFFu, last_cur = 0xFFFFFFFFu;
        u32 ptr = vm_read32(s_gcm_ctx_out_ea);
        u32 cur = ptr ? vm_read32(ptr + 0x8) : 0;
        if (ptr != last_ptr || cur != last_cur) {
            last_ptr = ptr; last_cur = cur;
            fprintf(stderr, "[CTX] gCellGcmCurrentContext@0x%08X -> 0x%08X  "
                    "begin=%08X end=%08X current=%08X callback=%08X  (ours=0x%08X)\n",
                    s_gcm_ctx_out_ea, ptr,
                    ptr ? vm_read32(ptr + 0x0) : 0, ptr ? vm_read32(ptr + 0x4) : 0,
                    cur, ptr ? vm_read32(ptr + 0xC) : 0, s_gcm_context_ea);
            fflush(stderr);
        }
    }

    u32 start_off = s_fifo_getoff;
    /* GCM_DRAINDBG: log one drain pass in GCM_DRAINDBG_EVERY (default 60). */
    static int s_drain_every = -1;
    if (s_drain_every < 0) { const char* e = getenv("GCM_DRAINDBG_EVERY");
                             s_drain_every = (e && atoi(e) > 0) ? atoi(e) : 60; }
    static int s_draindbg = -1;
    if (s_draindbg < 0) s_draindbg = getenv("GCM_DRAINDBG") ? 1 : 0;
    if (s_draindbg) {
        static int n = 0;
        if (n++ % s_drain_every == 0)
            printf("[DRAIN] getoff=%08X put=%08X ref=%08X ctx.current=%08X\n",
                   s_fifo_getoff, put, vm_read32(GCM_CONTROL_GUEST_ADDR + 8),
                   vm_read32(s_gcm_context_ea + 0x8));
    }

    /* GCM_SCANREF=1 (one-shot): list every NV406E_SET_REFERENCE actually
     * present in 0..put. "The title waits for a fence we never published" has
     * two very different causes -- we missed the command, or it was never
     * submitted -- and only a direct scan of the ring separates them. */
    { static int scanned = 0, scanref = -1;
      if (scanref < 0) scanref = getenv("GCM_SCANREF") ? 1 : 0;
      if (!scanned && scanref && put >= 0x19F0) { scanned = 1;
        unsigned found = 0;
        for (u32 io = 0; io + 8 <= put; io += 4) {
            u32 ea = gcm_io2ea(io); if (!ea) continue;
            u32 w = vm_read32(ea);
            if ((w & 0x1FFCu) == 0x0050u && (w >> 29) == 0) {
                u32 dea = gcm_io2ea(io + 4);
                fprintf(stderr, "[SCANREF] io=%08X w=%08X count=%u arg=%08X\n",
                        io, w, (w >> 18) & 0x7FFu, dea ? vm_read32(dea) : 0xDEADu);
                found++;
            }
        }
        fprintf(stderr, "[SCANREF] %u SET_REFERENCE in 0..%08X\n", found, put);
      } }

    /* GCM_FIFO_SNAP=N: dump N snapshots of the raw words at both ends of the
     * ring -- what `get` is about to decode, and what the title just wrote at
     * `put`. When get and put drift apart, the two windows say immediately
     * whether get is grinding through NOPs/garbage or the title is writing
     * somewhere get can never reach. The [FIFOSTEP] trace only ever fired on a
     * bad branch, which is exactly the case where the drift is silent. */
    { static int snap = -1;
      if (snap < 0) { const char* e = getenv("GCM_FIFO_SNAP"); snap = e ? atoi(e) : 0; }
      if (snap > 0 && put) {
          snap--;
          fprintf(stderr, "[SNAP] get=%08X put=%08X\n", s_fifo_getoff, put);
          for (int k = 0; k < 16; k++) {
              u32 gio = s_fifo_getoff + (u32)(k * 4), pio = put + (u32)(k * 4);
              u32 gea = gcm_io2ea(gio), pea = gcm_io2ea(pio);
              fprintf(stderr, "[SNAP]  get+%-3d io=%08X w=%08X   put+%-3d io=%08X w=%08X\n",
                      k * 4, gio, gea ? vm_read32(gea) : 0xDEADDEADu,
                      k * 4, pio, pea ? vm_read32(pea) : 0xDEADDEADu);
          }
          fflush(stderr);
      } }

    int budget = 0x100000;                    /* words per tick cap */
    /* GCM_DRAINDBG also reports WHY each pass stopped. A drain that ends far
     * short of `put` every tick is the signature of a FIFO that can never
     * catch up, and the reason is the whole diagnosis. */
    const char* why = "caught-up";
    while (s_fifo_getoff != put && budget-- > 0) {
        u32 ea = gcm_io2ea(s_fifo_getoff);
        if (!ea) {
            /* get is sitting on an IO offset with no mapping -- the title
             * branched into a region and then unmapped it, or the offset was
             * never valid. Breaking silently (what this did) leaves get stuck
             * there FOREVER: it can never reach put, the FIFO stops draining,
             * no fences publish, and anything waiting on ctrl->ref hangs with
             * nothing logged. Resynchronise to put instead. Commands between
             * here and put are lost, which is bad, but a permanently dead FIFO
             * is worse -- and now it says so. */
            static u32 last_bad; static int n;
            if (s_fifo_getoff != last_bad || n < 4) {
                last_bad = s_fifo_getoff;
                if (PS3_LOG_FIRST(n, 16))
                    fprintf(stderr, "[cellGcmSys] FIFO get=0x%08X has no IO "
                            "mapping -- resyncing to put=0x%08X\n",
                            s_fifo_getoff, put);
            }
            s_fifo_getoff = put;
            /* Whatever the walker had not reached is gone, and so are the flips
             * queued in it: none of them will ever be executed, so do not let a
             * flip wait on them. */
            s_fifo_flips_reached = s_fifo_flips_queued;
            why = "no-io-mapping";
            break;
        }
        u32 w = vm_read32(ea);
        /* Only remember offsets BELOW put -- those are positions in the
         * ring the title is writing. A park in another region is where the
         * walker gave up, not how far it got through the ring. */
        if (s_fifo_getoff < put) s_last_ring_off = s_fifo_getoff + 4;
        s_tr_off[s_tr_i % GCM_TRACE_N] = s_fifo_getoff;
        s_tr_w[s_tr_i % GCM_TRACE_N] = w;
        s_tr_i++;
        if (w && ((w & 0xE0000003u) == 0x20000000u || (w & 3u) == 1u || (w & 3u) == 2u)) {
            s_cf_off[s_cf_i % 8] = s_fifo_getoff; s_cf_w[s_cf_i % 8] = w; s_cf_i++; }
        /* GCM_WORD_STATS=<secs>: NOP words vs headers vs jumps/calls/returns
         * walked -- a frame that is mostly NOPs is reserved space someone
         * (an SPU job) was supposed to fill. */
        { static int ws = -1; static unsigned long long nop, hdr, jmp, cal, ret, t0;
          if (ws < 0) { const char* e = getenv("GCM_WORD_STATS"); ws = e ? atoi(e) : 0; }
          if (ws > 0) {
              if (!w && s_fifo_getoff < put) { static int mm = 0;
                  const u32 alias = s_fifo_getoff + 0x11000000u;
                  if (mm < 6 && ea != alias && vm_read32(alias)) { mm++;
                      fprintf(stderr, "[io2ea-mismatch] io=%08X walker_ea=%08X (w=0) alias=%08X w=%08X\n",
                              s_fifo_getoff, ea, alias, vm_read32(alias)); } }
              if (!w) nop++;
              else if ((w & 0xE0000003u) == 0x20000000u || (w & 3u) == 1u) jmp++;
              else if ((w & 3u) == 2u) cal++;
              else if (w == 0x00020000u) ret++;
              else hdr++;
              extern unsigned long long ps3_ms_now(void);
              const unsigned long long now = ps3_ms_now();
              if (!t0) t0 = now;
              if (now - t0 >= (unsigned long long)ws * 1000u) {
                  fprintf(stderr, "[words] nop=%llu hdr=%llu jump=%llu call=%llu ret=%llu get=0x%08X put=0x%08X jumps:",
                          nop, hdr, jmp, cal, ret, s_fifo_getoff, put);
                  for (u32 t = 4; t >= 1; t--) { u32 q = (s_cf_i - t) % 8;
                      fprintf(stderr, " %08X@%08X", s_cf_w[q], s_cf_off[q]); }
                  fprintf(stderr, "\n");
                  nop = hdr = jmp = cal = ret = 0; t0 = now;
              } } }
        /* A run of NOP words. God of War HD builds command blocks on SPUs into
         * fixed-size reservations and leaves the rest of each one zero: in
         * gameplay about 4.6 million NOPs a second against 1.2 million command
         * headers, and each NOP went through the whole decode below. The RSX
         * does nothing for them, so the run is passed over at once, up to
         * `put` or the end of this 1 MB IO page (the next word may map
         * elsewhere). Each NOP still spends a word of this tick's budget: the
         * skip is a faster decode, not a bigger tick, and VF5 depends on the
         * walker yielding at the cap (it lost 7 milestones when a whole run
         * cost one word). */
        if (!w && !wdiag) {
            const u32 page_end = (s_fifo_getoff | 0xFFFFFu) + 1u;
            const u32 lim = (put > s_fifo_getoff && put < page_end) ? put : page_end;
            u32 off = s_fifo_getoff + 4u, nea = ea + 4u;
            while (off < lim && budget > 0 && !vm_read32(nea)) { off += 4u; nea += 4u; budget--; }
            if (s_fifo_getoff < put) s_last_ring_off = off;
            s_fifo_getoff = off;
            continue;
        }
        u32 type = w >> 29;
        /* The walker is reading something other than the park it waited on:
         * it has left it, by the patched word (a JUMP elsewhere, or commands
         * written over the park) or by a resync. Forget the park here. Kept,
         * its start time survived until the walker next stopped at the same
         * address with the same put -- a title that reuses its command blocks
         * does that -- and that park then inherited a grace that had already
         * run out, so the jump-park resync fired at once and dropped the
         * commands the title was about to link in. */
        u32 jump_tgt = 0;
        const int is_jump = gcm_fifo_jump_target(w, &jump_tgt);
        if (park_off && (s_fifo_getoff != park_off || !is_jump || jump_tgt != park_off)) {
            const unsigned long long stood = ps3_ms_now() - park_since;
            static int late = 0;
            if (stood >= GCM_PARK_GRACE_MS && late++ < 20)
                printf("[cellGcmSys] FIFO park 0x%08X was filled after %llu ms\n", park_off, stood);
            park_off = 0;
        }

        if ((w & 0xFFFF0000u) == 0xFEAD0000u) {
            /* lv1 driver flip: statically-linked libgcm cellGcmSetFlip writes
             * this word into the FIFO instead of calling any import. Fire the
             * flip (status/count/handler) and STOP this drain so the ticker's
             * flip-gated present shows exactly the completed frame -- draining
             * on would mix the next frame's head into the batch (wave: every
             * frame split across 4 presents, layout flashing/zooming). */
            extern s32 cellGcmSetFlipCommand(u32 bufferId);
            s_fifo_getoff += 4;
            gcm_fifo_flip_resets_state(&s_state);
            /* Count the flip WORDS the title actually writes into the FIFO,
             * separately from the presents that result. When a title stops
             * appearing on screen the first question is which side stopped:
             * this counter still climbing while presents do not is a runtime
             * problem, both stopping together is the guest's. */
            { static unsigned long long flips = 0; static int dbg = -1;
              if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
              ++flips;
              if (dbg && (flips <= 8ull || (flips % 200ull) == 0))
                  fprintf(stderr, "[flipword] %llu FIFO flip words decoded%c",
                          flips, 10); }
            if (PS3_FT_ON()) { const uint64_t t = ps3_ft_now();
                               ps3_ft_span(PS3_FT_FLIP_FIFO, 0, w & 7u, 0, t, t); }
            ps3_trace_instant(PS3_TR_GCM_FLIP, w & 7u, 0);
            if ((w & 0xFFFFFF00u) == GCM_FLIP_MARKER) {
                /* Queued by _cellGcmSetFlipCommand, which already did the
                 * guest-visible half of the request. */
                gcm_set_current_display_buffer(w & 7u);
                s_flip_pending = 1;
                s_flip_request_count++;
                /* Not past `queued`: a resync may already have written off
                 * this flip. */
                if (s_fifo_flips_reached != s_fifo_flips_queued) s_fifo_flips_reached++;
            } else {
                cellGcmSetFlipCommand(w & 0xFFu);
            }
            /* Everything before the flip has been executed and nothing after
             * it: the moment the flipped buffer is the finished frame. */
            gcm_flip_snapshot();
            /* ...unless the FIFO is badly backlogged. One flip per drain is
             * right while `get` is keeping up with `put`; when it is megabytes
             * behind it is a deadlock, because the title's ring can only be
             * reclaimed as `get` advances. VF5 submits ~5x faster than one
             * flip per drain consumes, so its 4 MB ring fills, its own
             * buffer-full callback can never free space, and AMGL prints
             * "Command Buffer Overflow" forever. Past the threshold keep
             * draining -- the intermediate presents are frames we are too far
             * behind to show anyway. No-op for a title that is keeping up. */
            /* A wrapped ring has put behind get, and that is the most
             * backlogged it can be, not the least: God of War HD fills its
             * 3 MB ring at boot, wraps, and a walker stopping at every flip
             * then crawled ~1 KB a tick while the title wrote over the
             * commands ahead of it. */
            /* Present-each-flip: stop here whatever the backlog and wait for
             * the host to show this frame (cellGcm_take_flip_pending_each).
             * The catch-up below exists because a walker limited to one flip
             * per tick starves a title that is ahead; this hold lasts one
             * present, not one tick. */
            if (s_flip_each && s_flip_pending) {
                s_flip_hold_since_ms = ps3_ms_now();
                s_flip_hold = 1;
                why = "flip"; break;
            }
            if (gcm_fifo_backlog(put, s_fifo_getoff) < GCM_FIFO_CATCHUP_BYTES)
                { why = "flip"; break; }
            continue;
        }

        if (is_jump) {                         /* JUMP: 0x20000000 | offset, or offset | 1 */
            { static int _rd = -1; if (_rd < 0) _rd = getenv("GCM_RECDBG") ? 1 : 0;
              if (_rd) fprintf(stderr, "[JMP] %08X -> %08X (put=%08X)\n",
                               s_fifo_getoff, jump_tgt, put); }
            { u32 tgt = jump_tgt;
              if (!gcm_io2ea(tgt)) { gcm_fifo_bad_branch("JUMP", tgt, w); gcm_fifo_dump_around(s_fifo_getoff); gcm_fifo_resync_why("unmapped-JUMP", &s_fifo_getoff, put); break; }
              /* A JUMP to its own address is the "park the RSX here" idiom:
               * the title leaves it at the write head so the GPU stops if it
               * catches up, and overwrites it when the next segment is
               * appended. Taking it re-reads the same word forever -- 38.8 M
               * times in one Twisted Metal run, which is the drain burning the
               * CPU the guest needs. Stop this pass instead; the next one
               * re-reads the word, so a patched jump is still followed. */
              if (tgt == s_fifo_getoff) {
                  /* Parked. If the title has meanwhile moved `put` somewhere
                   * else, it has switched to its other segment and left this
                   * park standing -- it only patches a park when it reuses that
                   * block. Waiting for a patch that will not come freezes the
                   * FIFO for the rest of the run, so follow the write head. */
                  /* ...but not at once. A title that links its segments by
                   * patching the park moves `put` first and patches second:
                   * inFAMOUS 2 ends each of its main-memory command blocks in
                   * a park, writes the next commands at the ring start, sets
                   * put, and only then rewrites the park as a JUMP to them. A
                   * drain that lands between the two saw put elsewhere, went
                   * straight to it, and dropped everything from the ring
                   * start to put -- the frame's fence with it, so the title
                   * waited on that label for the rest of the run. Give the
                   * patch time to arrive, and resync only for a park that
                   * has stood with the same put for longer than any title
                   * takes between the two stores. */
                  if (put != s_fifo_getoff) {
                      extern unsigned long long ps3_ms_now(void);
                      const unsigned long long now = ps3_ms_now();
                      int hole = !s_hole_expired;
                      for (unsigned i = 0; i < 8; i++) hole &= s_put_seen[i] != s_fifo_getoff;
                      if (park_off != s_fifo_getoff || park_put != put) {
                          if (park_off != s_fifo_getoff) park_first = now;
                          park_off = s_fifo_getoff; park_put = put; park_since = now;
                      } else if (now - park_since >= gcm_park_grace_ms(hole) &&
                                 g_gcm_park_hold_hook &&
                                 now - park_first < gcm_park_hold_max_ms() &&
                                 g_gcm_park_hold_hook(s_fifo_getoff, put)) {
                          park_since = now;   /* a job can still fill this hole: keep waiting */
                      } else if (now - park_since >= gcm_park_grace_ms(hole) &&
                                 /* Read the park again before giving up on it.
                                  * An SPU job that fills a command-buffer hole
                                  * (Edge geometry reserves them as self-JUMPs)
                                  * can land between this pass's read and the
                                  * resync, which would then jump over the
                                  * commands it just wrote. */
                                 vm_read32(gcm_io2ea(s_fifo_getoff)) == w) {
                          park_off = 0;
                          s_hole_expired |= hole;
                          gcm_fifo_dump_around(s_fifo_getoff);
                          gcm_fifo_resync_why("jump-park", &s_fifo_getoff, put);
                      }
                  }
                  why = "parked";
                  s_park_pass = 1;
                  s_tr_parked = 1;
                  break;
              }
              if (tgt < s_fifo_getoff) s_fifo_back_jumps++;
              s_fifo_getoff = tgt;
              /* get is the RSX's fetch pointer: a title polling it sees the
               * GPU leave a segment as soon as the JUMP out of it is taken.
               * The end of the pass, where get is otherwise published, can
               * come tens of milliseconds later. GCM_GET_EQ_PUT keeps its
               * own value. */
              if (!gcm_get_eq_put()) vm_write32(GCM_CONTROL_GUEST_ADDR + 4, tgt); }
            continue;
        }
        if ((w & 3) == 2) {                    /* CALL: offset | 2 */
            { u32 tgt = w & 0x1FFFFFFCu;
              if (!gcm_io2ea(tgt)) { gcm_fifo_bad_branch("CALL", tgt, w); gcm_fifo_resync_why("unmapped-CALL", &s_fifo_getoff, put); break; }
              s_fifo_calloff = s_fifo_getoff + 4;
              s_fifo_getoff  = tgt; }
            continue;
        }
        if (w == 0x00020000u) {                /* RET */
            s_fifo_getoff = s_fifo_calloff;
            s_fifo_calloff = 0;
            continue;
        }
        if (type == 0 || type == 2) {          /* method (incrementing / NI) */
            u32 count  = (w >> 18) & 0x7FF;
            u32 method = w & 0x1FFCu;
            u32 subch  = (w >> 13) & 7;
            /* TCONST_FIFO=1: how the title actually streams vertex constants.
             * NV4097_SET_TRANSFORM_CONSTANT is a 32-register window; if a block
             * arrives NON-INCREMENTING then every dword carries the same method
             * and any handler that derives the constant slot from the method
             * offset writes them all on top of each other. */
            { static int tf = -1;
              if (tf < 0) { const char* e = getenv("TCONST_FIFO"); tf = e ? atoi(e) : 0; }
              if (tf && subch == 0) {
                  static u32 hist[2048]; static u32 tot[2048]; static int dumped = 0;
                  u32 mi = (method >> 2) & 2047;
                  hist[mi]++; tot[mi] += count;
                  static u64 seen = 0;
                  if (++seen == 200000ull && !dumped) { dumped = 1;
                      fprintf(stderr, "[TCFIFO] method histogram (blocks, dwords):%c", 10);
                      for (u32 k = 0; k < 2048; k++) if (hist[k])
                          fprintf(stderr, "[TCFIFO]   0x%04X  %8u blocks %10u dwords%c",
                                  k << 2, hist[k], tot[k], 10);
                  }
              } }
            /* NV406E semaphore: OFFSET(0x64) / ACQUIRE(0x68) / RELEASE(0x6C).
             *
             * These were falling through to rsx_process_method as "unknown method" --
             * i.e. no-ops. A title that syncs with cellGcmSetFlipCommandWithWaitLabel and
             * cellGcmGetLabelAddress (Twisted Metal does both) then waits on a label the
             * RSX is supposed to write and never sees it move, so it never appends its
             * next FIFO segment and the GPU sits on a park forever.
             *
             * RELEASE writes the value; ACQUIRE stops this drain pass without consuming
             * the method, so the next pass re-reads it -- which is what the hardware does
             * while it waits. Semaphore offsets index the same label window
             * cellGcmGetLabelAddress hands out. */
            if (subch == 0 && method == 0x1800u && gcm_report_hold()) {
                s_report_hold_pass = 1;
                break;
            }
            if (subch == 0 && (method == 0x64u || method == 0x68u || method == 0x6Cu)) {
                int sem_blocked = 0;
                for (u32 i = 0; i < count; i++) {
                    u32 dea = gcm_io2ea(s_fifo_getoff + 4 + i * 4);
                    if (!dea) break;
                    u32 m = (type == 0) ? method + i * 4 : method;
                    u32 v = vm_read32(dea);
                    u32 la = GCM_LABEL_GUEST_BASE + (s_sema_offset & 0xFFFFu);
                    { static int sn = 0, recdbg = -1; if (recdbg < 0) recdbg = getenv("GCM_RECDBG") ? 1 : 0;
                      if (recdbg && PS3_LOG_FIRST(sn, 12))
                        fprintf(stderr, "[SEMA] m=0x%02X v=0x%08X off=0x%X\n", m, v, s_sema_offset); }
                    /* PS3_FTRACE: an acquire this walker sat on is satisfied now. */
                    if (m == 0x68u && s_ft_sema_t0 && vm_read32(la) == v) {
                        ps3_ft_span(PS3_FT_SEMA, 0, s_sema_offset, v, s_ft_sema_t0, ps3_ft_now());
                        s_ft_sema_t0 = 0;
                    }
                    /* PS3RECOMP_TRACE: the same, as an async span. */
                    if (m == 0x68u && s_tr_sema_t0 && vm_read32(la) == v) {
                        ps3_trace_span(PS3_TR_RSX_SEMA_WAIT, s_tr_sema_t0, ps3_trace_now(), s_sema_offset, v);
                        s_tr_sema_t0 = 0;
                    }
                    if (m == 0x68u && vm_read32(la) == v) s_sema_bound_t0 = 0;
                    if (m == 0x64u)      s_sema_offset = v;
                    else if (m == 0x6Cu) {
                        /* First what was drawn into main memory, then the label. */
                        if (rsx_draw_engine_enabled()) rsx_draw_engine_method(m, v);
                        /* The RSX has fetched past a RELEASE before its
                         * semaphore write lands, so a guest that sees the
                         * label must also see `get` past the command. `get`
                         * was published only at a JUMP and at the end of the
                         * pass: Ratchet & Clank: Tools of Destruction waits
                         * for a label, then reads `get` once and spins until
                         * its own `put` equals it, which a snapshot from
                         * before the RELEASE never does. GCM_GET_EQ_PUT keeps
                         * publishing put at the end of the pass instead. */
                        if (!gcm_get_eq_put())
                            vm_write32(GCM_CONTROL_GUEST_ADDR + 4, s_fifo_getoff + 4 + count * 4);
                        atomic_thread_fence(memory_order_release);
                        vm_write32(la, v);
                        { static int rn = 0; if (s_sema_offset != 0x400u && PS3_LOG_FIRST(rn, 40))   /* TEMP */
                            fprintf(stderr, "[SEMA-REL] get=0x%08X off=0x%X val=0x%08X\n", s_fifo_getoff, s_sema_offset, v); }
                    }
                    else if (m == 0x68u && vm_read32(la) != v) {
            /* GCM_SEMA_ACQUIRE=1 makes ACQUIRE actually block, which is what
             * the hardware does. Off by default: a title whose label nothing
             * ever writes would wedge the drain permanently, and RELEASE on
             * its own is the half that unblocks a waiting guest. */
            static int blk = -1; static unsigned blk_ms;
            if (blk < 0) { const char* e = getenv("GCM_SEMA_ACQUIRE"); blk = e ? atoi(e) : 0;
                           const char* t = getenv("GCM_SEMA_ACQUIRE_MS"); blk_ms = t ? (unsigned)atoi(t) : 0; }
            /* GCM_SEMA_ACQUIRE=2: wait HERE instead of ending the pass. Mode 1
             * gives the drain back to its caller on every acquire that is not
             * met yet and looks again on the next pass, a millisecond or a
             * whole tick later: a title that acquires every frame crawls
             * (Twisted Metal: menus at 9 fps, the match never starts). Here
             * the walker stays on the acquire until the label has the value or
             * GCM_SEMA_ACQUIRE_MS (default 20 in this mode) has passed, then
             * goes on either way -- the producer is another thread (an SPU
             * job, the PPU), so it can write while this one waits.
             *
             * GCM_SEMA_ACQUIRE_OFFS=<hex>[,<hex>...] limits mode 2 to the
             * acquires at those label offsets; every other one is skipped as
             * in mode 0. Twisted Metal acquires 0x420, the label its SpuPostFX
             * thread writes when the frame's composite is in main memory,
             * right before the copy back to the surface it is scaled from:
             * honouring that one acquire is what shows whole frames. */
            static int offs_n = -1; static u32 offs[8];
            if (offs_n < 0) { offs_n = 0; const char* e = getenv("GCM_SEMA_ACQUIRE_OFFS");
                              for (const char* q = e; q && *q && offs_n < 8; ) {
                                  char* end; offs[offs_n++] = (u32)strtoul(q, &end, 16);
                                  if (end == q) { offs_n--; break; }
                                  q = end; while (*q == ',' || *q == ' ') q++; } }
            int offs_ok = offs_n == 0;
            for (int i = 0; i < offs_n; i++) if (offs[i] == s_sema_offset) offs_ok = 1;
            if (!blk || (blk == 2 && !offs_ok)) {
                /* Off, or not one of the listed offsets: passed. Said once per
                 * label, because a title can rely on one without a hang to show
                 * for it: Twisted Metal's movie player hands each picture to the
                 * RSX through label 0x450, and only its last one got stuck. */
                static u32 seen[16]; static int seen_n;
                int k = 0;
                while (k < seen_n && seen[k] != s_sema_offset) k++;
                if (k == seen_n && seen_n < 16) {
                    seen[seen_n++] = s_sema_offset;
                    fprintf(stderr, "[SEMA] acquire off=0x%X == 0x%08X passed without waiting (label 0x%08X); "
                                    "GCM_SEMA_ACQUIRE makes it wait\n", s_sema_offset, v, vm_read32(la));
                }
            } else
            if (blk == 2) {
                static unsigned long long n_wait, n_timeout, total_ms;
                extern unsigned long long ps3_ms_now(void);
                const unsigned long long limit = blk_ms ? blk_ms : 20u;
                const unsigned long long t0 = ps3_ms_now();
                unsigned long long now = t0;
                while (vm_read32(la) != v && (now = ps3_ms_now()) - t0 < limit) {
                    /* Yield for the first two milliseconds, then sleep: the
                     * producer may need this core, and a wait that long does
                     * not notice a millisecond more. */
#ifdef _WIN32
                    Sleep(now - t0 < 2 ? 0 : 1);
#else
                    if (now - t0 < 2) sched_yield(); else usleep(500);
#endif
                }
                n_wait++; total_ms += now - t0;
                if (vm_read32(la) != v) {
                    n_timeout++;
                    { static int tn; if (PS3_LOG_FIRST(tn, 12))
                        fprintf(stderr, "[SEMA] acquire off=0x%X == 0x%08X gave up after %llu ms (label 0x%08X, %llu of %llu)\n",
                                s_sema_offset, v, now - t0, vm_read32(la), n_timeout, n_wait); }
                }
                if (n_wait == 1ull || (n_wait % 4096ull) == 0)
                    fprintf(stderr, "[SEMA] mode 2: %llu acquires waited in place, %llu timed out "
                                    "(%llu ms limit), %.2f ms each; last off=0x%X want=0x%08X\n",
                            n_wait, n_timeout, limit, (double)total_ms / (double)n_wait,
                            s_sema_offset, v);
            } else
            if (blk) {
                /* GCM_SEMA_ACQUIRE_MS=<ms>: a bounded wait. The hardware waits
                 * for ever; an emulated producer that never comes (a boot-time
                 * label nobody services yet) would wedge the drain, so after
                 * <ms> on the same acquire it is consumed and said so. inFAMOUS 2
                 * acquires a label its SPU lighting writes each frame: waiting
                 * here is what orders the RSX's sampling after that write.
                 * The bound is per wait: Twisted Metal's frame limiter acquires
                 * the same label with the same value every frame, and a clock
                 * left running after a satisfied wait cut one short every <ms>. */
                static u32 b_off, b_val;
                extern unsigned long long ps3_ms_now(void);
                const unsigned long long now = ps3_ms_now();
                if (!s_sema_bound_t0 || b_off != s_sema_offset || b_val != v) { b_off = s_sema_offset; b_val = v; s_sema_bound_t0 = now; }
                if (!blk_ms || now - s_sema_bound_t0 < blk_ms) {
                    if (PS3_FT_ON() && !s_ft_sema_t0) s_ft_sema_t0 = ps3_ft_now();
                    if (!s_tr_sema_t0 && ps3_trace_on()) s_tr_sema_t0 = ps3_trace_now();
                    sem_blocked = 1; break;
                }
                { static int tn; if (PS3_LOG_FIRST(tn, 12))
                    fprintf(stderr, "[SEMA] acquire off=0x%X == 0x%08X gave up after %u ms (label 0x%08X)\n",
                            s_sema_offset, v, blk_ms, vm_read32(la)); }
                s_sema_bound_t0 = 0;
                if (s_tr_sema_t0) {   /* PS3RECOMP_TRACE: the bounded wait ended without the value */
                    ps3_trace_span(PS3_TR_RSX_SEMA_WAIT, s_tr_sema_t0, ps3_trace_now(), s_sema_offset, v);
                    s_tr_sema_t0 = 0;
                }
            }
        }
                }
                if (sem_blocked) { s_sema_blocked_pass = 1; break; }
                s_fifo_getoff += 4 + count * 4;
                continue;
            }
            const u32 bind_ea = method == 0 ? gcm_io2ea(s_fifo_getoff + 4) : 0;
            const int is_3d = count && rsx_subchannel_is_3d(&s_subch, subch, method, bind_ea ? vm_read32(bind_ea) : 0);
            /* A run of 3D methods inside one 1 MB IO page, with no per-word
             * diagnostic on: its words are contiguous in guest memory, so the
             * offset is translated once and the per-word checks below, none of
             * which can match, are skipped. Most of a frame's words come this
             * way (God of War HD: about five million vertex-program microcode and
             * constant words a second). */
            if (!wdiag && is_3d &&
                ((s_fifo_getoff + 4) >> 20) == ((s_fifo_getoff + count * 4) >> 20)) {
                const u32 dea = gcm_io2ea(s_fifo_getoff + 4);
                if (dea) {
                    if (type == 0 && rsx_process_vp_run(&s_state, method, vm_base + dea, count)) {
                        s_fifo_getoff += 4 + count * 4;
                        continue;
                    }
                    for (u32 i = 0; i < count; i++)
                        gcm_3d_method(&s_state, type == 0 ? method + i * 4 : method,
                                      vm_read32(dea + i * 4), legacy_state_live, s_fifo_getoff + 4 + count * 4);
                    s_fifo_getoff += 4 + count * 4;
                    continue;
                }
            }
            for (u32 i = 0; i < count; i++) {
                u32 dea = gcm_io2ea(s_fifo_getoff + 4 + i * 4);
                if (!dea) break;
                u32 m = (type == 0) ? method + i * 4 : method;
                /* GCM_SET_USER_COMMAND is method 0xEB00, which this decode
                 * splits into subchannel 7 / method 0x0B00 -- so it was landing
                 * in the 2D engine path and being dropped as unrecognised. It
                 * is not a 2D method at all: it tells the RSX to raise a
                 * USER_CMD interrupt, which is what ps1_netemu's flip path
                 * blocks on. */
                if (wdiag) { static int sd = -1; static unsigned long s7 = 0;
                  if (sd < 0) sd = getenv("GCM_SUBCH7") ? 1 : 0;
                  if (sd && subch == 7 && (PS3_LOG_FIRST(s7, 16)))
                      fprintf(stderr, "[subch7] method=0x%04X data=0x%08X\n",
                              m, vm_read32(dea)); }
                if (subch == 7 && m == 0x0B00u) {
                    extern void rsx_raise_user_cmd(u32 arg);
                    rsx_raise_user_cmd(vm_read32(dea));
                    /* A title that registered its handler with the HLE
                     * cellGcmSetUserHandler has no lv2 interrupt thread
                     * reading that event; its handler runs from the pump.
                     * The `continue` skips the 0xEB00 case below, so queue
                     * it for the pump here. */
                    if (s_user_handler_opd) cellGcmQueueUserCommand(vm_read32(dea));
                    continue;
                }
                /* GCM_OBJDBG=1: log every SET_OBJECT (method 0). The handle a
                 * title binds to a subchannel is what says which engine that
                 * subchannel drives (rsx_subchannel.h). */
                if (wdiag) { static int od = -1;
                  if (od < 0) { const char* e = getenv("GCM_OBJDBG"); od = e ? 1 : 0; }
                  if (od && m == 0) {
                      static unsigned seen[8]; static int have[8];
                      const unsigned h = vm_read32(dea);
                      if (subch < 8 && (!have[subch] || seen[subch] != h)) {
                          have[subch] = 1; seen[subch] = h;
                          printf("[GCM-OBJ] subch=%u SET_OBJECT handle=0x%08X%c",
                                 subch, h, 10); fflush(stdout);
                      } } }
                /* GCM_SUBCH_GATE=<file>: while <file> exists, log every method on a
                 * non-zero subchannel -- what each binding slot actually carries. */
                if (wdiag) { static const char* sg = (const char*)-1; static unsigned poll; static int open_g;
                  if (sg == (const char*)-1) sg = getenv("GCM_SUBCH_GATE");
                  const u32 cm3 = m & 0x1FFCu;
                  /* GCM_VAL_WATCH=<hex>: every FIFO word carrying that value, any method. */
                  { static u32 vw = 1;
                    if (vw == 1) { const char* e = getenv("GCM_VAL_WATCH"); vw = e ? (u32)strtoul(e, 0, 16) : 0; }
                    if (vw && vm_read32(dea) == vw) {
                        static int vn; if (PS3_LOG_FIRST(vn, 64))
                            printf("[valwatch] subch=%u method=0x%04X = 0x%08X get=0x%X%c", subch, m, vw, s_fifo_getoff, 10);
                    } }
                  /* ...and surface offsets (colour 0x210/0x218/0x288/0x28C, zeta 0x214) and texture 1 offset */
                  if (sg && !subch && (cm3 == 0x210 || cm3 == 0x214 || cm3 == 0x218 || cm3 == 0x288 || cm3 == 0x28C ||
                                       cm3 == 0x1A20)) {
                      if ((poll++ & 255u) == 0) { FILE* g = fopen(sg, "rb"); open_g = g != NULL; if (g) fclose(g); }
                      if (open_g) printf("[surfreg] 0x%04X = 0x%08X%c", cm3, vm_read32(dea), 10);
                  }
                  if (sg && subch) {
                      if ((poll++ & 255u) == 0) { FILE* g = fopen(sg, "rb"); open_g = g != NULL; if (g) fclose(g); }
                      if (open_g) printf("[subch] %u 0x%04X = 0x%08X%c", subch, m, vm_read32(dea), 10);
                  } }
                /* Mirror the whole method stream into the live NV4097->D3D12
                 * engine (caner / canersaka). Inert unless RSX_LIVE_DRAW is set.
                 * A 3D word goes in as subchannel 0's, any other with its
                 * subchannel bits, which keep it out of the 3D state. */
                if (wdiag) { static int live = -1;
                  if (live < 0) live = rsx_live_draw_enabled();
                  if (live) rsx_live_draw_method(is_3d ? m : (subch << 13) | m, vm_read32(dea)); }
                /* GCM_METHOD_HIST=<secs>: every <secs>, the most frequent
                 * (subchannel, method) pairs dispatched since the last report --
                 * what a frame is actually made of when nothing draws. */
                if (wdiag) { static int hs = -1; static u32 cnt[8][0x800]; static unsigned long long t0;
                  if (hs < 0) { const char* e = getenv("GCM_METHOD_HIST"); hs = e ? atoi(e) : 0; }
                  if (hs > 0) {
                      cnt[subch & 7][(m & 0x1FFCu) >> 2]++;
                      extern unsigned long long ps3_ms_now(void);
                      const unsigned long long now = ps3_ms_now();
                      if (!t0) t0 = now;
                      if (now - t0 >= (unsigned long long)hs * 1000u) {
                          t0 = now;
                          fprintf(stderr, "[mhist]");
                          for (int top = 0; top < 16; top++) {
                              u32 bs = 0, bm = 0, bc = 0;
                              for (u32 sc = 0; sc < 8; sc++) for (u32 mi = 0; mi < 0x800; mi++)
                                  if (cnt[sc][mi] > bc) { bc = cnt[sc][mi]; bs = sc; bm = mi; }
                              if (!bc) break;
                              fprintf(stderr, " %u:%04X=%u", bs, bm << 2, bc);
                              cnt[bs][bm] = 0;
                          }
                          fprintf(stderr, "\n");
                          memset(cnt, 0, sizeof cnt);
                      } } }

                /* And into the platform-neutral register-file draw engine,
                 * which is the macOS path under PS3RECOMP_RSX_ENGINE=dispatch.
                 * It gets the 3D words, as subchannel 0's, and the driver
                 * methods; the other engines' work is done here. */
                if (wdiag) { static int eng = -1;
                  if (eng < 0) eng = rsx_draw_engine_enabled();
                  const u32 full = (subch << 13) | m;
                  if (eng && (is_3d || full >= 0xE000u))
                      rsx_draw_engine_method(is_3d ? m : full, vm_read32(dea)); }

                /* RSX_LIVE_FEED_DBG=1: what the FIFO actually carries. Counted
                 * for any run, live engine or not, so the method stream and the
                 * backend's draw callbacks can be compared in one measurement. */
                if (wdiag) { static int fdbg = -1;
                  if (fdbg < 0) fdbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
                  if (fdbg) {
                      static long long n_be = 0, n_va = 0, n_ia = 0, tick = 0;
                      const u32 cm = m & 0x1FFCu;
                      if      (cm == 0x1808u) n_be++;
                      else if (cm == 0x1814u) n_va++;
                      else if (cm == 0x1824u) n_ia++;
                      if (((++tick) % 200000) == 0)
                          printf("[feed] begin_end=%lld draw_arrays=%lld draw_index=%lld\n",
                                 n_be, n_va, n_ia), fflush(stdout);
                  } }

                /* Driver methods (0xE9xx, 0xEBxx) occupy bits 2-15 of the
                 * FIFO word; the standard 11-bit extraction (w & 0x1FFC)
                 * truncates them.  Reconstruct the full address the same way
                 * the draw-engine call above does. */
                { const u32 mfull = (subch << 13) | m;
                if (mfull == 0xEB00u || mfull == 0xEB04u) {
                    cellGcmQueueUserCommand(vm_read32(dea));
                } else if (mfull == 0xE920u || mfull == 0xE924u) {
                    cellGcmSetFlipCommand(vm_read32(dea) & 7u);
                } else if (is_3d) {
                    gcm_3d_method(&s_state, m, vm_read32(dea), legacy_state_live, s_fifo_getoff + 4 + count * 4);
                } else
                    gcm_2d_method(subch, m, vm_read32(dea));
                }
            }
            s_fifo_getoff += 4 + count * 4;
            continue;
        }
        { static int _uw = 0; if (PS3_LOG_FIRST(_uw, 16) && getenv("RTT_DUMP"))
            fprintf(stderr, "[FIFOUW] unknown word 0x%08X at getoff 0x%X\n", w, s_fifo_getoff); }
        s_fifo_getoff += 4;                    /* unknown word: skip */
    }

    /* Walker watchdog. Everything above recovers from a *recognised* stall --
     * a branch we cannot take, a park the title abandoned. A walker that stops
     * for any other reason simply freezes `get` for the rest of the run and
     * nothing renders again, and which of those happens is a race, so the same
     * boot renders one time in five. If `get` has not moved across several
     * passes while `put` is somewhere else, there is work the walker will
     * never reach: resynchronise to the write head. Same trade as the
     * unmapped-get path -- commands are lost, the FIFO lives. */
    /* The stuck-detector above only fires when `get` stops MOVING. A walker
     * going in circles moves plenty -- it just never arrives. Twisted Metal
     * and flOw both write one ring and their JUMPs lead to `put`; VF5 does
     * not. AMGL leaves libgcm's default ring at IO 0 parked on its own JUMP
     * loop and drives the RSX from a second buffer it mapped at IO 0xA00000,
     * so the walker circulates the default ring forever, `get` never reaches
     * `put`, the title's ring is never reclaimed, and AMGL prints "Command
     * Buffer Overflow" until it runs off the end of its own mapping.
     *
     * A drain that burns its ENTIRE word budget without arriving is that
     * signature: no legitimate frame leaves a million words pending, and a
     * genuine burst clears within a tick or two. Circling does not, so
     * require several passes in a row before following the write head.
     *
     * ponytail: consecutive-budget-burn is a heuristic, not a proof. The real
     * fix is knowing which buffer the RSX is bound to -- that needs the
     * SetQueueHandler / context-switch path modelled, not a walker rule. */
    { static int burned = 0, passes = -1;
      if (passes < 0) { const char* e = getenv("GCM_FIFO_CIRCLE_PASSES");
                        passes = e ? atoi(e) : 4; }
      if (passes && budget <= 0 && s_fifo_getoff != put) {
          if (++burned >= passes) {
              static int n = 0;
              if (PS3_LOG_FIRST(n, 8))
                  fprintf(stderr, "[cellGcmSys] FIFO walker circling (get=0x%08X, "
                          "put=0x%08X, full budget burned x%d) -- following the "
                          "write head\n", s_fifo_getoff, put, burned);
              /* What the walker circles in: the words at get, and where the
               * buffer it is in was jumped/called from (GCM_CIRCLE_DUMP=1). */
              if (n <= 3 && getenv("GCM_CIRCLE_DUMP"))
                  for (u32 t = 0; t < 8; t++) {
                      u32 q = (s_cf_i + t) % 8;
                      if (s_cf_w[q]) fprintf(stderr, "[circle-jump] at io=%08X w=%08X\n", s_cf_off[q], s_cf_w[q]);
                  }
              if (n <= 3 && getenv("GCM_CIRCLE_DUMP"))
                  for (int k = -8; k <= 24; k++) {
                      u32 io = s_fifo_getoff + (u32)(k * 4), ea = gcm_io2ea(io);
                      if (ea) fprintf(stderr, "[circle] %+3d io=%08X ea=%08X w=%08X\n", k, io, ea, vm_read32(ea));
                  }
              gcm_fifo_resync_why("circling", &s_fifo_getoff, put);
              burned = 0;
          }
      } else burned = 0; }

    /* A drain stopped on a semaphore acquire (GCM_SEMA_ACQUIRE) holds `get`
     * on purpose: that is the wait, not a stuck walker, and the acquire's own
     * bound (GCM_SEMA_ACQUIRE_MS) is what ends it. So is a self-JUMP park,
     * which GCM_PARK_GRACE_MS ends. This counter counts drain passes, not
     * time: both stop every pass at the same `get`, so it fired a few
     * milliseconds in and resynced to put. For a park that is before the
     * title has patched it into a JUMP to the commands it just wrote at the
     * ring start, and the resync dropped them: inFAMOUS 2 stopped presenting
     * for good that way in about one New Marais run in five ("stuck-get" at a
     * self-jump with no "jump-park" before it). */
    { static u32 last = 0xFFFFFFFFu; static int stuck = 0;
      if (s_sema_blocked_pass || s_park_pass || s_report_hold_pass) {
          stuck = 0; last = s_fifo_getoff;
          s_sema_blocked_pass = 0; s_park_pass = 0; s_report_hold_pass = 0; }
      else if (s_fifo_getoff == last && s_fifo_getoff != put) {
          if (++stuck >= 8) { gcm_fifo_dump_around(s_fifo_getoff);
                             gcm_fifo_resync_why("stuck-get", &s_fifo_getoff, put); stuck = 0; }
      } else { stuck = 0; last = s_fifo_getoff; } }

    /* Publish progress: get chases put; ref advances at most ONE queued fence
     * per tick (gcm_ref_push/gcm_ref_publish_one above) so every SET_REFERENCE
     * value stays observable to equality-waiters. The wrap recycle path polls
     * the drained EA. */
    if (s_draindbg) {
        static int n2 = 0;
        if (n2++ % s_drain_every == 0)
            fprintf(stderr, "[DRAINEND] %s: %08X -> %08X (%u bytes), put=%08X\n",
                    why, start_off, s_fifo_getoff, s_fifo_getoff - start_off, put);
    }
    /* Recycle the TITLE'S OWN command buffer when its callback will not.
     *
     * gCellGcmCurrentContext points at the title's context, not the one
     * cellGcmInit handed back: Virtua Fighter 5's is a 512 KB ring at EA
     * 0x4AE00000, and the buffer-full callback AMGL installs (0x006A8030) only
     * prints "[AMGL]:[ERROR] Command Buffer Overflow!" and returns 0 -- which
     * libgcm's gcmReserve reads as "retry", so the title writes straight past
     * `end` into unmapped memory and never renders again.
     *
     * Hardware never reaches that state because the ring is recycled once the
     * RSX has consumed it. Do the same here, on the title's context, and only
     * when it is provably safe: the walker has drained everything the title
     * submitted (get == put) and `current` is within one reserve of `end`.
     * A title whose own callback recycles never reaches that state, so this is
     * inert for every port that works today.
     *
     * ponytail: append the JUMP at `current` the way the SDK's own callback
     * does, rather than tracking a second copy of the ring's geometry. */
    /* Not on a segmented ring: its `begin` is the current segment, and the
     * segment callback (gcm_fifo_next_segment) keeps the title inside it. */
    if (s_gcm_ctx_out_ea && !(s_seg_size && vm_read32(s_gcm_ctx_out_ea) == s_gcm_context_ea)) {
        u32 ctx = vm_read32(s_gcm_ctx_out_ea);
        u32 begin = ctx ? vm_read32(ctx + 0x0) : 0;
        u32 end   = ctx ? vm_read32(ctx + 0x4) : 0;
        u32 cur   = ctx ? vm_read32(ctx + 0x8) : 0;
        /* `get == put` -- a fully drained FIFO -- was too strict. It holds
         * while a title is only clearing, and stops holding the moment its SPU
         * work starts producing real command volume: the walker then always has
         * a backlog, the recycle never fires, and the ring overflows again.
         * That is exactly where Virtua Fighter 5 stalls once its "SPU Delegate"
         * group starts feeding the renderer.
         *
         * Hardware does not need a drained FIFO either -- only that the bytes
         * about to be overwritten have already been read. So require the walker
         * to be a margin PAST `begin` instead: the head of the ring is consumed,
         * which is the region the guest is about to write. */
        u32 io_begin_chk = begin ? gcm_ea2io(begin) : 0xFFFFFFFFu;
        int head_consumed =
            (io_begin_chk != 0xFFFFFFFFu) &&
            (s_fifo_getoff == put ||
             (s_fifo_getoff > io_begin_chk &&
              s_fifo_getoff - io_begin_chk >= GCM_RECYCLE_MARGIN));
        /* Already overrun. gcmReserve writes past `end` when its callback
         * declines to recycle (AMGL's only prints), and once the guest is out
         * there the walker follows into memory that is not the ring: `get`
         * stops advancing, head_consumed can never become true again, and the
         * title is wedged for good -- which is exactly where Virtua Fighter 5
         * stops, at the same flip every run however long it is left.
         *
         * There is nothing left to protect at that point. Recycling loses
         * whatever was written past the end; not recycling loses the rest of
         * the run. */
        /* A pass that stopped at a flip has a backlog on purpose (the next
         * frame), and teleporting `get` to `begin` would drop it -- fence
         * writes included, so the title then waits on a reference that never
         * comes (The Simpsons Arcade Game froze at its 4th recycle). The next
         * pass drains to `put` and recycles then. */
        if (!strcmp(why, "flip") && s_fifo_getoff != put) head_consumed = 0;
        /* Only once the title has been SEEN to overrun. Near `end` is also
         * where a title whose callback does recycle sits just before calling
         * it: Tornado Outbreak's steps its context through 64 KB segments of a
         * larger ring, and recycling under it from this thread rewound put/get
         * behind its callback's bookkeeping -- which then waited forever for a
         * GET that could not arrive. A callback that declines (AMGL's) always
         * overruns first, so the first overrun is recycled by the path above
         * and near-end recycling is enabled from then on. */
        static int s_title_overran = 0;
        /* ...and seen twice. This thread reads the three words while the title
         * may be moving its context to the next block: the old `end` with the
         * new `current` looks overrun too. Recycling then runs the block
         * again, NOTIFYs and labels included, and every later frame waits for
         * a label one frame off (Twisted Metal, which chains 256 KB blocks).
         * A real overrun is still there, on the same buffer, a pass later. */
        static u32 s_over_begin = 0, s_over_end = 0;
        const int over = begin && end > begin && cur > end;   /* `end` is the last word: cur == end is full, not overrun */
        const int over_again = over && s_over_begin == begin && s_over_end == end;
        s_over_begin = over ? begin : 0;
        s_over_end   = over ? end : 0;
        if (s_fifo_recycle_waiting) head_consumed = 0;   /* its callback is recycling */
        else if (over && !over_again) head_consumed = 0;
        else if (over) { head_consumed = 1; s_title_overran = 1; }
        if (begin && end > begin && cur >= begin && cur + GCM_RECYCLE_SLACK >= end
                && head_consumed && s_title_overran) {
            u32 io_begin = gcm_ea2io(begin);
            if (io_begin != 0xFFFFFFFFu) {
                u32 jmp_at = (cur <= end) ? cur : end;   /* `end` is the JUMP's own slot */
                vm_write32(jmp_at, 0x20000000u | io_begin);   /* JUMP -> begin */
                vm_write32(ctx + 0x8, begin);                 /* current = begin */
                vm_write32(GCM_CONTROL_GUEST_ADDR + 0, io_begin);  /* put */
                s_fifo_getoff = io_begin;                          /* get */
                put = io_begin;
                /* Count it as the walker taking the JUMP to begin. The title's
                 * own callback can be recycling at the same moment: a pass that read
                 * the mark clear before the callback set it can still land here.
                 * Otherwise the callback waits for a backward JUMP when GET is
                 * already at begin == put. God of War HD stopped for 2-4 s at
                 * random points in gameplay this way. */
                s_fifo_back_jumps++;
                static int n = 0;
                if (PS3_LOG_FIRST(n, 8))
                    fprintf(stderr, "[cellGcmSys] recycled the title's own ring "
                            "(ctx=0x%08X begin=0x%08X end=0x%08X) -- its callback "
                            "does not%c", ctx, begin, end, 10);
            }
        }
    }

    g_gcm_fifo_drained_ea = gcm_io2ea(s_fifo_getoff);
    /* GCM_GET_EQ_PUT=1: publish `get` as having reached `put` rather than where
     * the walker actually is. A probe, not a fix -- it removes the back-pressure
     * a title uses to avoid overwriting commands the GPU has not read. It exists
     * to answer one question for a title that reports its ring full while the
     * walker says it is drained: is the title reading `get`, or something else?
     * If the overflow survives this, `get` is not what it consults. */
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, gcm_get_eq_put() ? put : s_fifo_getoff);

    AcquireSRWLockExclusive(&s_ref_pub_lock);                           /* ref */
    gcm_ref_publish_one();
    ReleaseSRWLockExclusive(&s_ref_pub_lock);
}

/* FIFO command-buffer-full callback body. The title's inline gcmReserve calls
 * context->callback(context, count) (routed here via the synthetic OPD) when the
 * ring's `current` nears `end`. Real libgcm flushes, waits for the RSX `get` to
 * pass, then recycles `current` to `begin`. We mirror that: wait (bounded) for
 * the ticker drain to consume everything up to `current`, then reset current to
 * begin. Runs on the guest thread; the ticker owns all rendering, so we only
 * pointer-shuffle here (the drain's own wrap-detect handles s_get). Without this
 * the ring never recycles and the whole pipeline wedges once the FIFO wraps
 * (~200 frames at the 256KB default), which looked like a GPU/driver hang. */
static u32 gcm_ea2io(u32 ea)
{
    u32 page = ea >> 20;
    if (page >= 65536) return 0xFFFFFFFFu;
    u16 io_page = s_io_address_table[page];
    if (io_page == 0xFFFF) return 0xFFFFFFFFu;
    return ((u32)io_page << 20) | (ea & 0xFFFFFu);
}

/* The buffer-full callback on a segmented ring (GCM_FIFO_SEGMENT), what
 * RPCS3's cellGcmCallback does: close the segment with a JUMP to the next one,
 * publish `put` up to that JUMP so the walker can start, wait while the next
 * segment still holds commands it has not read (only when the ring is a whole
 * lap behind), and point the context at the next segment. */
static void gcm_fifo_next_segment(u32 ctx)
{
    const u32 cur = vm_read32(ctx + 0x8), end = vm_read32(ctx + 0x4);
    u32 next = end + 4;
    if (next < s_ring_begin || next + s_seg_size > s_ring_end) next = s_ring_begin;
    const u32 io_cur = gcm_ea2io(cur), io_next = gcm_ea2io(next);
    if (io_cur == 0xFFFFFFFFu || io_next == 0xFFFFFFFFu || cur > end) return;
    vm_write32(cur, 0x20000000u | io_next);              /* JUMP -> next segment */
    /* The JUMP has to be in memory before `put` lets the walker reach it. */
    atomic_thread_fence(memory_order_release);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, io_cur);      /* put: up to the JUMP */
    if (s_gcm_kick_ev) SetEvent(s_gcm_kick_ev);          /* start the walker now */
    /* The walker is a whole lap behind only if it is still inside the next
     * segment. Bounded on no progress, like the recycle wait below. */
    int idle = 0;
    u32 last_get = s_fifo_getoff;
    while (s_fifo_getoff >= io_next && s_fifo_getoff < io_next + s_seg_size && idle < 2000) {
        Sleep(1);
        if (s_fifo_getoff != last_get) { last_get = s_fifo_getoff; idle = 0; }
        else idle++;
    }
    if (idle >= 2000) {
        static int warned = 0;
        if (PS3_LOG_FIRST(warned, 4))
            printf("[cellGcmSys] fifo segment: walker stalled in the next segment (get=0x%08X)%c",
                   s_fifo_getoff, 10);
    }
    vm_write32(ctx + 0x0, next);
    vm_write32(ctx + 0x8, next);
    vm_write32(ctx + 0x4, next + s_seg_size - 4);
}

/* Room for `bytes` more at the context's write head. On the segmented ring a
 * full segment is closed and the next one opened, as the title's own reserve
 * would; elsewhere this only checks, with the recycle slack. */
static int gcm_ctx_room(u32 ctx, u32 bytes)
{
    if (s_seg_size && ctx == s_gcm_context_ea) {
        if (vm_read32(ctx + 0x8) + bytes > vm_read32(ctx + 0x4)) gcm_fifo_next_segment(ctx);
        return vm_read32(ctx + 0x8) + bytes <= vm_read32(ctx + 0x4);
    }
    return vm_read32(ctx + 0x8) + bytes + GCM_RECYCLE_SLACK <= vm_read32(ctx + 0x4);
}

void cellGcm_fifo_recycle(u32 ctx_ea)
{
    if (!ctx_ea) return;
    if (s_seg_size && ctx_ea == s_gcm_context_ea) { gcm_fifo_next_segment(ctx_ea); return; }
    u32 begin   = vm_read32(ctx_ea + 0x0);
    u32 current = vm_read32(ctx_ea + 0x8);
    if (current <= begin) return;                       /* nothing to recycle */

    if (getenv("CELLMARK_BLINKDBG"))
        printf("[RECYCLE] ring wrap: current=0x%08X -> begin=0x%08X\n", current, begin);

    static int s_recdbg = -1;
    if (s_recdbg < 0) s_recdbg = getenv("GCM_RECDBG") ? 1 : 0;
    if (s_recdbg)
        fprintf(stderr, "[REC>] tid=%lu begin=%08X cur=%08X put=%08X get=%08X drained=%08X\n",
                GetCurrentThreadId(), begin, current,
                vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 4),
                g_gcm_fifo_drained_ea);

    /* Do what the SDK's default command-buffer-full callback does: append a
     * JUMP-to-begin at the write head and move `put` to begin. The FIFO walker
     * consumes the tail, follows the jump, and idles at begin; then it's safe
     * for the guest to write from begin (that region was consumed long ago). */
    u32 io_begin = gcm_ea2io(begin);
    const u32 back_jumps0 = s_fifo_back_jumps;
    u32 tail_put = 0xFFFFFFFFu;
    s_fifo_recycle_waiting = 1;
    if (io_begin != 0xFFFFFFFFu) {
        vm_write32(current, 0x20000000u | io_begin);            /* JUMP begin  */
        /* The jump has to be in guest memory before `put` moves behind the
         * walker's `get`. Program order is not enough on arm64: the walker
         * may observe the new `put`, find `get` != `put`, and read the old
         * word at `current` before the jump lands there. */
        atomic_thread_fence(memory_order_release);
        /* If GET is already at begin, publishing begin would describe an
         * empty queue. Publish the filled tail first; once GET reaches the
         * jump, publish its destination to let the walker consume it. */
        if (vm_read32(GCM_CONTROL_GUEST_ADDR + 4) == io_begin)
            tail_put = gcm_ea2io(current);
        vm_write32(GCM_CONTROL_GUEST_ADDR + 0,
                   tail_put == 0xFFFFFFFFu ? io_begin : tail_put);
    }

    /* Wait (bounded ~2s) for the walker to consume the tail + take the jump so
     * no commands are lost; a stalled ticker degrades to dropped commands.
     * "Took the jump" is a backward JUMP counted after the one written above.
     * Comparing the drained EA with begin let the wait through at once when
     * the walker had not moved yet (drained starts at begin), and the title
     * then overwrote megabytes of commands the RSX had never read. */
    /* The bound is on the walker making no progress, not on the total wait: a
     * title that fills a 3 MB ring with hundreds of tiny frames at boot (God of
     * War HD) leaves a backlog the draw engine needs tens of seconds to execute,
     * and giving up after 2 s handed the title megabytes of commands to write
     * over. A walker that has stopped moving still ends the wait after 2 s, and
     * 60 s caps the whole thing. */
    int spins = 0, idle = 0;
    u32 last_get = s_fifo_getoff;
    while (io_begin != 0xFFFFFFFFu && s_fifo_back_jumps == back_jumps0 &&
           idle < 2000 && spins < 60000) {
        if (tail_put != 0xFFFFFFFFu && vm_read32(GCM_CONTROL_GUEST_ADDR + 4) == tail_put) {
            vm_write32(GCM_CONTROL_GUEST_ADDR + 0, io_begin);
            tail_put = 0xFFFFFFFFu;
        }
        Sleep(1); spins++;
        if (s_fifo_getoff != last_get) { last_get = s_fifo_getoff; idle = 0; }
        else idle++;
        if (s_recdbg && spins % 1000 == 0)
            fprintf(stderr, "[REC~] %d ms: walker get=%08X put=%08X back_jumps=%u\n",
                    spins, s_fifo_getoff, vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                    s_fifo_back_jumps);
    }
    if (s_fifo_back_jumps == back_jumps0 && io_begin != 0xFFFFFFFFu) {
        static int warned = 0;
        if (PS3_LOG_FIRST(warned, 4))
            printf("[cellGcmSys] fifo recycle: drain stalled (drained=0x%08X begin=0x%08X, %d ms)\n",
                   g_gcm_fifo_drained_ea, begin, spins);
    }

    if (tail_put != 0xFFFFFFFFu) vm_write32(GCM_CONTROL_GUEST_ADDR, io_begin);
    vm_write32(ctx_ea + 0x8, begin);                    /* recycle ring to base */
    s_fifo_recycle_waiting = 0;                          /* current no longer reads end */

    if (s_recdbg)
        fprintf(stderr, "[REC<] tid=%lu cur-now=%08X put=%08X get=%08X drained=%08X spins=%d\n",
                GetCurrentThreadId(), vm_read32(ctx_ea + 0x8),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 0),
                vm_read32(GCM_CONTROL_GUEST_ADDR + 4),
                g_gcm_fifo_drained_ea, spins);
}

/* A host that brings its backend up on another thread -- a frame clock that
 * opens the window while the title boots -- can register the draw engine after
 * the title has already called cellGcmSetDisplayBuffer. The engine then knows
 * no scanout, and every flip presents whatever surface happens to be bound:
 * Twisted Metal on Linux showed an offscreen target instead of its composited
 * display buffer. rsx_draw_engine_init calls this to catch up. */
void cellGcm_replay_display_buffers_to_engine(void)
{
    for (u32 i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i])
            rsx_draw_engine_set_display_buffer(i, 0, s_display_buffers[i].offset,
                                               s_display_buffers[i].pitch,
                                               s_display_buffers[i].width,
                                               s_display_buffers[i].height);
}

/* NID: 0xDC09357E */
s32 cellGcmSetDisplayBuffer(u32 bufferId, u32 offset, u32 pitch,
                            u32 width, u32 height)
{
    printf("[cellGcmSys] SetDisplayBuffer(id=%u, offset=0x%X, pitch=%u, %ux%u)\n",
           bufferId, offset, pitch, width, height);

    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    s_display_buffers[bufferId].offset = offset;
    s_display_buffers[bufferId].pitch  = pitch;
    s_display_buffers[bufferId].width  = width;
    s_display_buffers[bufferId].height = height;
    s_display_buffer_set[bufferId] = 1;

    /* Tell the live engine too, or it has no registered scanout to present and
     * falls back to whatever surface happens to be current. Display buffers are
     * always in RSX local memory (location 0). */
    if (rsx_live_draw_enabled())
        rsx_live_draw_set_display_buffer(bufferId, 0, offset, pitch, width, height);
    if (rsx_draw_engine_enabled())
        rsx_draw_engine_set_display_buffer(bufferId, 0, offset, pitch, width, height);

    return CELL_OK;
}

/* Backend query (not a guest API): is this raw RSX offset a registered
 * display buffer? Used to split display draws (-> backbuffer) from
 * offscreen render-to-texture passes. */
int cellGcmOffsetIsDisplay(u32 offset)
{
    for (int i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i] && s_display_buffers[i].offset == offset)
            return 1;
    return 0;
}

/* Backend query (not a guest API): the display buffer the current flip names,
 * as offset/pitch/size in RSX local memory. Backs the CPU-blit scanout
 * fallback -- a software-rendered title writes its display buffer straight
 * into guest VRAM and never records RSX work, so the D3D12 backend presents
 * the guest bytes directly. Returns 1 when a buffer is registered. */
int cellGcm_current_scanout(u32* offset, u32* pitch, u32* width, u32* height)
{
    const u32 id = s_current_display_buffer_id & 7u;
    if (!s_display_buffer_set[id])
        return 0;
    if (offset) *offset = s_display_buffers[id].offset;
    if (pitch)  *pitch  = s_display_buffers[id].pitch;
    if (width)  *width  = s_display_buffers[id].width;
    if (height) *height = s_display_buffers[id].height;
    return 1;
}

/* NID: 0xEAA52F23 */
/* How many display buffers the title has actually registered. cellResc needs
 * it to know how far to rotate its flip target; nothing else about the set is
 * anyone else's business, so this stays a count rather than exposing the array. */
u32 cellGcm_display_buffer_count(void)
{
    u32 n = 0;
    for (u32 i = 0; i < CELL_GCM_MAX_DISPLAY_BUFFER_NUM; i++)
        if (s_display_buffer_set[i]) n++;
    return n;
}

static s32 gcm_flip_request(u32 bufferId, int in_fifo)
{
    /* A frame boundary for PS3_CLOCK_STEP_CAP (runtime/syscalls/sys_timer.c);
     * does nothing when that is off. */
    { extern void ps3_clock_frame_mark(void); ps3_clock_frame_mark(); }
    /* GCM_FLIPCOUNT=1: every flip, with a timestamp. FLIP_DBG caps at 20 lines,
     * which answers "did it ever flip?" and not "is it still flipping, and how
     * fast?" -- the question that matters when a title stops appearing on
     * screen. Virtua Fighter 5 does not use the in-FIFO 0xFEADxxxx flip word at
     * all (that counter stays at zero for the whole run); it flips through
     * cellGcmSetFlip, so this is where its frame rate actually is. */
    { static int dbg = -1;
      if (dbg < 0) dbg = getenv("GCM_FLIPCOUNT") ? 1 : 0;
      if (dbg) {
          extern unsigned long long ps3_ms_now(void);
          static unsigned long long n = 0, t0 = 0;
          unsigned long long now = ps3_ms_now();
          if (!t0) t0 = now;
          ++n;
          if (n <= 400ull || (n % 10ull) == 0)
              fprintf(stderr, "[flip] %llu at %llu ms%c", n, now - t0, 10);
      } }

    /* GCM_FLIP_BT=<n>: dump the flipping thread's guest stack for the flips
     * around n. When a title renders correctly for a while and then stops
     * submitting -- no error, no unresolved import, no overflow -- the only
     * thing separating the last good frame from the first missing one is what
     * the render path was doing on each. This is the window onto that. */
    { static long long at = -2;
      if (at == -2) { const char* e = getenv("GCM_FLIP_BT"); at = e ? atoll(e) : -1; }
      if (at >= 0) {
          static unsigned long long m = 0;
          ++m;
          if ((long long)m >= at - 5 && (long long)m <= at + 5) {
              extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
              extern void ppu_dump_guest_stack(ppu_context*, const char*);
              if (g_active_ctx) {
                  char tag[48];
                  snprintf(tag, sizeof tag, "flip#%llu", m);
                  ppu_dump_guest_stack(g_active_ctx, tag);
                  { extern void ppu_dump_bctrl_ring(uint32_t, const char*);
                    ppu_dump_bctrl_ring((uint32_t)g_active_ctx->thread_id, tag); }
              }
          }
      } }

    { static int _n=0, _fd=-1; if (_fd < 0) _fd = getenv("FLIP_DBG") ? 1 : 0;
      if (_fd && PS3_LOG_FIRST(_n, 20))
        fprintf(stderr, "[FLIP] SetFlipCommand(buf=%u) set=%d\n",
                bufferId, bufferId < CELL_GCM_MAX_DISPLAY_BUFFER_NUM ? s_display_buffer_set[bufferId] : -1); }
    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (!s_display_buffer_set[bufferId])
        return CELL_GCM_ERROR_INVALID_VALUE;


    /* in_fifo: the flip sits in the command stream as a GCM_FLIP_MARKER, and
     * the drain does this half when it reaches it (see the 0xFEAD case). */
    if (!in_fifo) {
        gcm_set_current_display_buffer(bufferId);
        s_flip_pending = 1;   /* ticker: present BEFORE the next drain */
        s_flip_request_count++;
        s_flip_direct_pending = 1;
    }
    /* Flip requested but not yet shown: a subsequent cellGcmSetWaitFlip blocks
     * until the present thread's cellGcmTickFlip marks it done (vsync). */
    FLIP_LOCK();
    s_flip_status = CELL_GCM_FLIP_STATUS_WAITING;
    s_flip_req_seq++;
    FLIP_UNLOCK();
    /* cellGcmGetLastFlipTime is stamped where the flip completes (the vblank
     * that shows it: the ticker paths above), not here at the request. */
    if (PS3_FT_ON()) { const uint64_t t = ps3_ft_now();
                       ps3_ft_span(PS3_FT_FLIP_REQ, 0, bufferId, (uint32_t)in_fifo, t, t); }
    ps3_trace_instant(PS3_TR_GCM_FLIP_REQ, bufferId, (uint32_t)in_fifo);

    /* Invoke via OPD resolution, not a raw call into guest code.
     *
     * On hardware this callback fires when the flip COMPLETES, at vsync --
     * which is what cellGcmTickFlip does. Calling it again here, at request
     * time, is a compatibility wart: some titles need the early edge, but a
     * title that issues its first flip while still initialising then runs its
     * handler against half-built state. Tokyo Jungle faults that way, in
     * func_001F2D3C, dereferencing a singleton it has not constructed yet.
     * GCM_FLIPCB_ONTICK=1 leaves the callback to the tick alone. */
    if (s_flip_handler_opd && g_ps3_guest_caller && !gcm_flipcb_on_tick_only())
        g_ps3_guest_caller(s_flip_handler_opd, 0, 0, 0, 0, 0, 0, 0, 0);  /* head 0 = primary display */

    return CELL_OK;
}

s32 cellGcmSetFlipCommand(u32 bufferId) { return gcm_flip_request(bufferId, 0); }

/* The real _cellGcmSetFlipCommand appends the flip to the command buffer, so
 * the RSX flips once it has executed everything queued before it. Firing it
 * at call time instead presented whatever the drain had reached by then --
 * and the title has not even flushed its frame's tail yet: The Simpsons Arcade
 * Game calls it with ctx->current ~2.4 KB past put, so frames showed without
 * their last draws (a dialog, a dimming overlay) for one flip. Write a marker
 * at ctx->current instead; the drain stops at it and fires the flip there,
 * exactly as it does for the 0xFEAD words a statically-linked libgcm emits.
 * Returns 0 when there is no room or ctx is not a mapped command buffer. */
static int gcm_flip_into_fifo(u32 ctx, u32 bufferId)
{
    if (!ctx || bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM ||
        !s_display_buffer_set[bufferId]) return 0;
    /* Never near the end: those bytes are the title's reserve before its
     * ring wraps, and the recycle above keys on them. On a segmented ring a
     * full segment is closed first instead. */
    if (!gcm_ctx_room(ctx, 8)) return 0;
    const u32 end = vm_read32(ctx + 4), cur = vm_read32(ctx + 8);
    if (gcm_ea2io(cur) == 0xFFFFFFFFu) return 0;
    vm_write32(cur, GCM_FLIP_MARKER | bufferId);
    s_fifo_flips_queued++;
    /* Wrap here, on the guest thread, once the ring is nearly used -- what the
     * SDK's buffer-full callback does. Otherwise the drain thread recycles it
     * (see "recycled the title's own ring"), rewriting ctx->current and put
     * while the guest may be between advancing current and flushing: put
     * then lands on begin, the guest's closing fence is never executed, and
     * it spins on `ref` for good. Safe when the walker has left the head of
     * the ring well behind, which is the region the guest writes next.
     *
     * Only for a ring the runtime owns, i.e. one whose buffer-full callback is
     * still the runtime's (cellGcmSetupContext installs it). A title with its
     * own callback manages its own buffers, and its context need not be a ring
     * at all: Killzone 3 flips on a 0x30000-byte draw context whose `end`
     * moves down as it allocates from the top, so it always looks nearly full.
     * Rewinding it to `begin` in mid-frame cut the frame short, dropping the
     * fence release in its tail, and the title then waited for it forever. */
    const u32 begin = vm_read32(ctx), io_begin = gcm_ea2io(begin);
    const u32 cb_opd = vm_read32(ctx + 0xC);
    const int runtime_ring = cb_opd && vm_read32(cb_opd) == GCM_FIFO_CALLBACK_SENTINEL_EA;
    if (runtime_ring && !s_seg_size && end - (cur + 4) < GCM_FLIP_WRAP_BYTES && io_begin != 0xFFFFFFFFu &&
        s_fifo_getoff >= io_begin + GCM_RECYCLE_MARGIN) {
        vm_write32(cur + 4, 0x20000000u | io_begin);   /* JUMP -> begin */
        vm_write32(ctx + 8, begin);
        return 1;
    }
    vm_write32(ctx + 8, cur + 4);
    return 1;
}

/* cellGcmSetFlip(context, buffer_id) — immediate flip request. PSL1GHT's
 * gcmSetFlip import (NID 0xDC09357E) lands here; without it vkcube's flip was
 * a no-op, GetFlipStatus never cleared, and init timed out into exit(-1). */
s32 cellGcmSetFlip(void* context, u32 bufferId)
{
    (void)context;   /* command context — flip is immediate in HLE */
    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xD01B570F */
s32 cellGcmSetFlipCommandWithWaitLabel(u32 bufferId, u32 labelIndex, u32 labelValue)
{
    if (labelIndex >= CELL_GCM_MAX_LABEL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    /* Wait until the label reaches the expected value (instant in HLE). Labels
     * live in guest memory (see cellGcmGetLabelAddress) so the game can poll. */
    vm_write32(GCM_LABEL_GUEST_BASE + labelIndex * GCM_LABEL_STRIDE, labelValue);

    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xA2478CA3 */
s32 cellGcmSetPrepareFlip(void* ctx, u32 bufferId)
{
    (void)ctx;  /* command buffer context -- not used in HLE */

    if (bufferId >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (!s_display_buffer_set[bufferId])
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetPrepareFlip(bufferId=%u)\n", bufferId);

    gcm_set_current_display_buffer(bufferId);
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_flip_request_count++;
    s_last_flip_time = ps3_system_time_us();

    /* Invoke the guest flip handler via OPD resolution -- s_flip_handler holds
     * the raw guest OPD (e.g. 0x530D70); calling it as a host function pointer
     * jumps into guest code and crashes. See cellGcmSetFlipCommand for why
     * GCM_FLIPCB_ONTICK exists. */
    if (s_flip_handler_opd && g_ps3_guest_caller && !gcm_flipcb_on_tick_only())
        g_ps3_guest_caller(s_flip_handler_opd, 0, 0, 0, 0, 0, 0, 0, 0);

    /* The buffer id, not CELL_OK: a title can keep this and later pass it to
     * cellGcmSetFlipImmediate. MLB The Show 16 does, so with 0 here every
     * flip named buffer 0 while it rendered into 0 and 1 in turn, and the
     * picture stepped back to the older buffer. */
    return (s32)bufferId;
}

/* NID: 0x1BFAB6EE */
CellGcmDisplayInfo* cellGcmGetDisplayBufferByFlipIndex(u32 index)
{
    u32 id = index % CELL_GCM_MAX_DISPLAY_BUFFER_NUM;
    return &s_display_buffers[id];
}

/* NID: 0x8BADE8BE */
u32 cellGcmGetCurrentDisplayBufferId(void)
{
    return s_current_display_buffer_id;
}

/* NID: 0xD9B7653E */
void cellGcmSetFlipHandler(CellGcmFlipHandler handler)
{
    /* `handler` is a guest OPD address — store as such and remember
     * the legacy host-typed value too for any callers still using
     * the old API style. Real dispatch goes through
     * cellGcmDispatchVBlank()/DispatchFlip() via g_ps3_guest_caller. */
    printf("[cellGcmSys] SetFlipHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_flip_handler_opd = (u32)(size_t)handler;
    s_flip_handler = handler;
    { u32 c = s_flip_handler_opd ? vm_read32(s_flip_handler_opd) : 0; if (c) s_flip_handler_code = c; }
    gcm_update_handler_mask();
}

/* NID: 0xA547ADDE */
void cellGcmSetVBlankHandler(CellGcmVBlankHandler handler)
{
    printf("[cellGcmSys] SetVBlankHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_vblank_handler_opd = (u32)(size_t)handler;
    s_vblank_handler = handler;
    { u32 c = s_vblank_handler_opd ? vm_read32(s_vblank_handler_opd) : 0; if (c) s_vblank_handler_code = c; }
    gcm_update_handler_mask();
}

/* NID: 0xF9BFCDA3 */
void cellGcmSetSecondVHandler(CellGcmSecondVHandler handler)
{
    printf("[cellGcmSys] SetSecondVHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_second_v_handler_opd = (u32)(size_t)handler;
    s_second_v_handler = handler;
}

/* NID: 0x0B4B62D5 */
void cellGcmSetUserHandler(CellGcmUserHandler handler)
{
    printf("[cellGcmSys] SetUserHandler(opd=0x%08X)\n", (unsigned)(size_t)handler);
    s_user_handler_opd = (u32)(size_t)handler;
    s_user_handler = handler;
    gcm_update_handler_mask();
}

/* NID: 0x63387071 (0x21AC3697 is cellGcmAddressToOffset) */
u64 cellGcmGetLastFlipTime(void)
{
    return s_last_flip_time;
}

/* ---------------------------------------------------------------------------
 * Address translation / IO mapping
 * -----------------------------------------------------------------------*/

/* NID: 0x0E6B0DFF */
/* Mirror the host tables into the guest window the title will index. */
static void gcm_publish_offset_tables(void)
{
    for (u32 i = 0; i < GCM_OFFSET_TABLE_PAGES; i++) {
        vm_write16(GCM_OFFSET_TABLE_IO_ADDR + i * 2, s_io_address_table[i]);
        vm_write16(GCM_OFFSET_TABLE_EA_ADDR + i * 2, s_ea_address_table[i]);
    }
    s_offset_tables_published = 1;   /* from here on, gcm_mirror_offset_entry */
}

s32 cellGcmGetOffsetTable(CellGcmOffsetTable* table)
{
    u32 ea = (u32)(uintptr_t)table;
    if (!ea)
        return CELL_GCM_ERROR_INVALID_VALUE;

    gcm_publish_offset_tables();

    /* The guest struct is two 4-byte EAs, not two host pointers. */
    vm_write32(ea + 0, GCM_OFFSET_TABLE_IO_ADDR);
    vm_write32(ea + 4, GCM_OFFSET_TABLE_EA_ADDR);
    return CELL_OK;
}

/* NID: 0xDB769B32 */
static u32 gcm_io_alloc(u32 size);   /* defined below */

s32 cellGcmAddressToOffset(u32 address, u32* offset)
{
    /* `offset` is a GUEST address; write big-endian via vm_write32. A port's
     * own code that passes &variable would have the offset written into the
     * title's memory, at the low half of that address, and never see it:
     * Twisted Metal's port did, and one run had the word land in a draw list. */
    if ((uintptr_t)offset > 0xFFFFFFFFu) {
        static int n = 0;
        if (PS3_LOG_FIRST(n, 4))
            printf("[cellGcmSys] AddressToOffset REFUSED: out-param %p is a host pointer, not a guest address\n", (void*)offset);
        return CELL_GCM_ERROR_INVALID_VALUE;
    }
    uint32_t off_ea = (uint32_t)(uintptr_t)offset;
    if (!off_ea)
        return CELL_GCM_ERROR_INVALID_VALUE;
    /* A2O_DBG=<N>: the EA->offset conversions a title asks for. A texture bound
     * at an offset nothing ever writes usually means the offset came from an EA
     * in a space we classified wrongly, and that is only visible here. */
    { static int cap = -1, k = 0;
      if (cap < 0) { const char* e = getenv("A2O_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && k < cap) { k++;
        u32 nz = 0;
        for (u32 i = 0; i < 0x400u; i += 13) if (vm_base && vm_base[address + i]) nz++;
        printf("[A2O] ea=0x%08X  (first 1KB nonzero=%u/79)\n", address, nz); } }

    /* Local memory: offset = address - localBase. Record the offset page as
     * LOCAL-derived so cellGcmResolveOffset can disambiguate it from an IO
     * (main-memory) offset with the same page number -- the two offset spaces
     * overlap, and a title with a large IO region (gcm/cube: 16MB) otherwise
     * gets its VRAM vertex/texture/FP reads resolved into the empty command
     * buffer. */
    if (address >= s_config.localAddress &&
        address < s_config.localAddress + s_config.localSize) {
        u32 loff = address - s_config.localAddress;
        /* Written only when it changes: this runs for every local address a
         * title converts (God of War HD: tens of thousands a second), and a
         * store of the same byte still takes the line from the drain thread,
         * which reads it in cellGcmResolveLocated. */
        if ((loff >> 20) < sizeof(s_local_offset_page) && !s_local_offset_page[loff >> 20])
            s_local_offset_page[loff >> 20] = 1;
        vm_write32(off_ea, loff);
        return CELL_OK;
    }

    /* IO-mapped main memory: consult offset table */
    u32 page = address >> 20;
    if (page < 65536 && s_io_address_table[page] != 0xFFFF) {
        u32 io_page = s_io_address_table[page];
        vm_write32(off_ea, (io_page << 20) | (address & 0xFFFFF));
        return CELL_OK;
    }

    /* Legacy fallback for initial IO region */
    if (s_config.ioAddress != 0 && address >= s_config.ioAddress &&
        address < s_config.ioAddress + s_config.ioSize) {
        vm_write32(off_ea, address - s_config.ioAddress);
        return CELL_OK;
    }

    /* Auto-map unmapped main memory. On real hardware PSL1GHT pre-maps its
     * whole RSX heap in gcmInitBody, so its libraries never call MapMainMemory
     * before handing an EA to the RSX (Tiny3D's command ring lives in an
     * sys_mmapper region). Mirror that by mapping the 1MB page on first use.
     *
     * The bound used to be a flat `< 0x40000000`, which is not a description of
     * anything -- RSX local memory is already handled at the top of this
     * function against its real base, and the raw-SPU window at 0x30000000 sits
     * *below* the old bound, so it was not keeping that out either. What it did
     * do was exclude titles whose RSX-visible heap lives high: Virtua Fighter 5
     * maps 0x4A900000..0x4B400000 and then hands us 0x4B400040, which fell past
     * 0x40000000, skipped the auto-map, and failed -- 976 times a boot, leaving
     * the title with no offsets to draw with (20 draws in five minutes).
     *
     * So the test is now what it always meant: anything below RSX local memory
     * is main memory. Local is checked first and returns above, so reaching
     * here with an address under localAddress means an unmapped main-memory
     * page, which is exactly the case this fallback exists for. */
    /* NULL is not a buffer. Auto-mapping it costs an IO page and, worse, hands
     * the title a real-looking offset for guest address 0 -- so an EA the title
     * computed as NULL (a failed allocation, an out-param it never filled)
     * silently becomes a valid RSX offset instead of an error it could notice.
     * The Orange Box's chooser asks for exactly this, and the page it burned was
     * the one the following cellGcmMapMainMemory would otherwise have taken. */
    if (address < 0x100000u) {
        printf("[cellGcmSys] AddressToOffset REFUSED: ea 0x%08X is not a mappable "
               "address (page 0)\n", address);
        vm_write32(off_ea, 0);
        return CELL_GCM_ERROR_INVALID_VALUE;
    }

    u32 auto_map_limit = s_config.localAddress ? s_config.localAddress : 0x40000000u;
    if (address < auto_map_limit && s_gcm_initialized) {
        u32 ea_page = address & ~0xFFFFFu;
        u32 io      = gcm_io_alloc(0x100000u);
        if (io == 0xFFFFFFFFu) {
            printf("[cellGcmSys] AddressToOffset: no free IO page to auto-map ea 0x%08X\n", address);
            vm_write32(off_ea, 0);
            return CELL_GCM_ERROR_FAILURE;
        }
        populate_offset_table(ea_page, io, 0x100000u);
        /* Record it in the mapping list too, not just the offset table.
         *
         * These are two different structures answering two different questions,
         * and only the offset table was being filled in. The FIFO walker
         * resolves io -> ea through the MAPPING LIST (find_io_mapping_by_io),
         * so an auto-mapped range was invisible to it: a JUMP into one reported
         * "no IO mapping", the walker resynced straight to put, and every fence
         * in the skipped range was lost -- which strands a title spinning on
         * ctrl->ref with no way to see why. Both paths have to agree about what
         * is mapped. */
        IoMapping* m = find_free_mapping();
        if (m) {
            m->ea = ea_page; m->io = io; m->size = 0x100000u; m->active = 1;
            s_io_mapping_count++;
        } else {
            printf("[cellGcmSys] WARNING: auto-map has no free IO mapping slot; "
                   "the FIFO will not be able to walk io 0x%08X\n", io);
        }
        printf("[cellGcmSys] AddressToOffset: auto-mapped ea 0x%08X -> io 0x%08X\n",
               ea_page, io);
        vm_write32(off_ea, io | (address & 0xFFFFFu));
        return CELL_OK;
    }

    printf("[cellGcmSys] WARNING: AddressToOffset failed for 0x%08X\n", address);
    vm_write32(off_ea, 0);
    { static int _d = -1; if (_d < 0) _d = getenv("A2O_FAILDBG") ? 1 : 0;
      if (_d) { static int _n = 0; if (PS3_LOG_FIRST(_n, 12))
          fprintf(stderr, "[A2O] FAILED ea=0x%08X (not in local or IO space)%c",
                  address, 10); } }
    return CELL_GCM_ERROR_FAILURE;
}

/* IO-offset space allocator for main-memory mappings. It never hands out a
 * page that is mapped, the Init command-buffer region included: handing out io
 * 0 (the old s_local_mem_allocated bump, which begins at 0) remapped the FIFO's
 * own io page -- demosaic's cellGcmMapMainMemory(sys heap) got offset 0,
 * io2ea(0) then resolved into its heap (all zeros) and the RSX walker consumed
 * every frame's commands as no-ops (no draws, label fence never written, guest
 * waited forever). */
/* First fit over the IO -> EA table: the lowest run of 1MB IO pages that no
 * mapping holds. A bump pointer kept across cellGcmInit (Init wipes the tables
 * and claims io 0..ioSize itself) handed a later map IO pages inside the Init
 * window: a title that maps 2MB before Init left the pointer at 0x300000, and
 * its next map took io 0x300000 onwards, on top of the window. Command buffers
 * in that part of its IO heap then resolved into the other mapping, the FIFO
 * walker read zeros and resynced, and a frame's commands were lost. Searching
 * the table cannot hand out a page that is in use.
 * Returns 0xFFFFFFFF when no run is free. */
#define GCM_IO_PAGES 256u   /* the RSX's 256MB IO window (cellGcmGetMaxIoMapSize) */
static u32 gcm_io_alloc(u32 size)
{
    const u32 need = (size + 0xFFFFFu) >> 20;
    u32 run = 0;
    for (u32 p = 1; p < GCM_IO_PAGES && need; p++) {   /* io 0 is the FIFO's own page */
        run = (s_ea_address_table[p] == 0xFFFF) ? run + 1 : 0;
        if (run == need) return (p + 1 - need) << 20;
    }
    return 0xFFFFFFFFu;
}

/* NID: 0x2A6FBA9C */
s32 cellGcmMapMainMemory(u32 ea, u32 size, u32* offset)
{
    /* Log the REQUEST before validating it. Every rejection below used to
     * happen before the only printf in this function, so a title whose
     * mapping we refused looked -- in the log -- like a title that never asked.
     * Virtua Fighter 5 then fails cellGcmAddressToOffset ~976 times a boot for
     * addresses immediately past the region it did get, draws 20 times instead
     * of thousands, and never flips; the refusal that would explain it was
     * invisible. Same lesson as the savedata early returns. */
    printf("[cellGcmSys] MapMainMemory(ea=0x%08X, size=0x%X)\n", ea, size);

    if (!offset) {
        printf("[cellGcmSys] MapMainMemory REFUSED: offset out-param is NULL\n");
        return CELL_GCM_ERROR_INVALID_VALUE;
    }
    /* Size and EA must both be 1MB aligned. */
    if (size == 0 || (size & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapMainMemory REFUSED: size 0x%X is not a non-zero multiple of 1MB\n", size);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if ((ea & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapMainMemory REFUSED: ea 0x%08X is not 1MB aligned\n", ea);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }

    /* Before cellGcmInit there is no IO page table to map into (the reference
     * emulator returns NO_IO_PAGE_TABLE here too). Accepting the map only for
     * Init to wipe it left the title holding an offset that Init then gave to
     * its own window. */
    if (!s_gcm_initialized) {
        printf("[cellGcmSys] MapMainMemory REFUSED: cellGcmInit has not run (no IO page table)\n");
        return CELL_GCM_ERROR_NO_IO_PAGE_TABLE;
    }

    /* A free slot first, then the IO region: allocating the region before
     * the slot check leaked IO space on every refused call. */
    IoMapping* mapping = find_free_mapping();
    if (!mapping) {
        printf("[cellGcmSys] WARNING: no free IO mapping slots\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    u32 io_offset = gcm_io_alloc(size);
    if (io_offset == 0xFFFFFFFFu) {
        printf("[cellGcmSys] MapMainMemory REFUSED: no free run of 0x%X bytes of IO space\n", size);
        return CELL_GCM_ERROR_NO_IO_PAGE_TABLE;
    }
    printf("[cellGcmSys] MapMainMemory -> io 0x%08X\n", io_offset);

    mapping->ea     = ea;
    mapping->io     = io_offset;
    mapping->size   = size;
    mapping->active = 1;
    s_io_mapping_count++;

    populate_offset_table(ea, io_offset, size);

    vm_write32((uint32_t)(uintptr_t)offset, io_offset);   /* guest out-param */
    return CELL_OK;
}

/* NID: 0x5A41C10F */
s32 cellGcmMapEaIoAddress(u32 ea, u32 io, u32 size)
{
    /* Logged before validation, and every failure path named -- same reason as
     * cellGcmMapMainMemory above. Two of these returned silently AFTER the log
     * line as well, so even a call that got that far could vanish. */
    printf("[cellGcmSys] MapEaIoAddress(ea=0x%08X, io=0x%08X, size=0x%X)\n", ea, io, size);

    if ((ea & 0xFFFFF) != 0 || (io & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: ea 0x%08X / io 0x%08X not 1MB aligned\n", ea, io);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if (size == 0 || (size & 0xFFFFF) != 0) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: size 0x%X is not a non-zero multiple of 1MB\n", size);
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    }
    if (find_mapping_by_ea(ea) != NULL) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: ea 0x%08X is already mapped\n", ea);
        return CELL_GCM_ERROR_ADDRESS_OVERWRAP;
    }

    IoMapping* mapping = find_free_mapping();
    if (!mapping) {
        printf("[cellGcmSys] MapEaIoAddress REFUSED: no free IO mapping slots\n");
        return CELL_GCM_ERROR_FAILURE;
    }

    mapping->ea     = ea;
    mapping->io     = io;
    mapping->size   = size;
    mapping->active = 1;
    s_io_mapping_count++;

    populate_offset_table(ea, io, size);

    return CELL_OK;
}

/* NID: 0x626E8518 */
s32 cellGcmMapEaIoAddressWithFlags(u32 ea, u32 io, u32 size, u32 flags)
{
    /* RPCS3 cellGcmSys.cpp accepts exactly STRICT_ORDERING (not an arbitrary
     * bit mask). The software FIFO already reads shared guest memory in FIFO
     * order after its acquire fence; there is no relaxed DMA mapping path to
     * select here. Preserve that path rather than pretending to enable a new
     * ordering mode by storing an unused flag. */
    if (flags != CELL_GCM_IOMAP_FLAG_STRICT_ORDERING)
        return CELL_GCM_ERROR_INVALID_VALUE;
    if ((ea | io | size) & 0xFFFFFu || !size)
        return CELL_GCM_ERROR_INVALID_ALIGNMENT;
    const u64 ea_end = (u64)ea + size;
    const u64 io_end = (u64)io + size;
    /* The HLE models the standard 256 MiB RSX IO aperture. Widen sums before
     * checking bounds so wrapping inputs cannot publish aliases at page 0. */
    if (ea_end > 0x100000000ull || io_end > 0x10000000ull)
        return CELL_GCM_ERROR_INVALID_VALUE;
    /* The legacy mapper checks only an identical EA base. Preflight complete
     * intervals on both sides so a rejected flagged map changes neither the
     * mapping list nor either direction of the translation table. */
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        const IoMapping* m = &s_io_mappings[i];
        if (m->active &&
            (((u64)ea < (u64)m->ea + m->size && ea_end > m->ea) ||
             ((u64)io < (u64)m->io + m->size && io_end > m->io)))
            return CELL_GCM_ERROR_ADDRESS_OVERWRAP;
    }
    return cellGcmMapEaIoAddress(ea, io, size);
}

/* NID: 0xDB23E867 (disambiguation by context) */
s32 cellGcmUnmapEaIoAddress(u32 ea)
{
    IoMapping* mapping = find_mapping_by_ea(ea);
    if (!mapping)
        return CELL_GCM_ERROR_FAILURE;

    printf("[cellGcmSys] UnmapEaIoAddress(ea=0x%08X)\n", ea);

    clear_offset_table(mapping->ea, mapping->io, mapping->size);
    mapping->active = 0;
    s_io_mapping_count--;

    return CELL_OK;
}

/* NID: 0x3B9BD5BD */
s32 cellGcmUnmapIoAddress(u32 io)
{
    IoMapping* mapping = find_mapping_by_io(io);
    if (!mapping)
        return CELL_GCM_ERROR_FAILURE;

    printf("[cellGcmSys] UnmapIoAddress(io=0x%08X)\n", io);

    clear_offset_table(mapping->ea, mapping->io, mapping->size);
    mapping->active = 0;
    s_io_mapping_count--;

    return CELL_OK;
}

/* NID: 0xC47D0812 */
s32 cellGcmIoOffsetToAddress(u32 ioOffset, u32* ea)
{
    uint32_t ea_ea = (uint32_t)(uintptr_t)ea;   /* guest out-param */
    if (!ea_ea)
        return CELL_GCM_ERROR_INVALID_VALUE;

    u32 page = ioOffset >> 20;
    if (page < 65536 && s_ea_address_table[page] != 0xFFFF) {
        u32 ea_page = s_ea_address_table[page];
        vm_write32(ea_ea, (ea_page << 20) | (ioOffset & 0xFFFFF));
        return CELL_OK;
    }

    printf("[cellGcmSys] WARNING: IoOffsetToAddress failed for 0x%08X\n", ioOffset);
    vm_write32(ea_ea, 0);
    return CELL_GCM_ERROR_FAILURE;
}

/* Resolve an RSX FIFO offset (from a vertex-array / texture / surface method)
 * to a guest effective address the backend can read via vm_base + addr.
 *
 * An RSX offset refers to either IO-mapped *main* memory or *local* video
 * memory, distinguished on hardware by a per-object location bit that the
 * command stream no longer carries by the time the backend sees it. Resolve by
 * table: if the offset's 1MB page is IO-mapped, it's main memory; otherwise it
 * is local video memory (localAddress + offset). IO mappings are sparse (the
 * command/IO window is a few MB) while local objects sit high in the local
 * heap, so this disambiguates every real case — only offsets inside the small
 * IO window are treated as main. */
u32 cellGcmResolveOffset(u32 offset)
{
    u32 page = offset >> 20;
    /* A page the guest derived from a LOCAL EA resolves to VRAM even when the
     * IO table also covers that page number (overlapping offset spaces). */
    if (page < sizeof(s_local_offset_page) && s_local_offset_page[page])
        return s_config.localAddress + offset;
    if (page < 65536) {
        u16 ea_page = s_ea_address_table[page];
        if (ea_page != 0 && ea_page != 0xFFFF)
            return ((u32)ea_page << 20) | (offset & 0xFFFFF);
    }
    return s_config.localAddress + offset;
}

/* IO-table-first resolve: skip the local-page shortcut and ask the IO offset
 * table, falling back to VRAM only if the page is unmapped. cellGcmResolveOffset
 * prefers local for any page the guest ever derived from a local EA, which is
 * right for a title that really does keep the data in VRAM but wrong for one
 * that builds its textures in main memory on pages whose numbers happen to
 * collide. Returns 0 when the IO table has no mapping, so a caller can tell
 * "not IO-mapped" from "IO-mapped at 0".
 *
 * The RSX's IO window is 512 MB, and the address bits above it do not take
 * part. Starhawk's decal job writes its index buffer's EA (0x407BFA80) where
 * the offset (0x007BFA80) belongs. Sent to VRAM as unmapped, that wrapped
 * around to the game's own code, and its instructions drew as indices. */
u32 cellGcmResolveIO(u32 offset)
{
    for (;;) {
        const u16 ea_page = s_ea_address_table[offset >> 20];
        if (ea_page != 0 && ea_page != 0xFFFF)
            return ((u32)ea_page << 20) | (offset & 0xFFFFF);
        if (offset < 0x20000000u) return 0;
        offset &= 0x1FFFFFFFu;
    }
}

/* Location-aware resolve. RSX offsets are TWO overlapping number spaces --
 * LOCAL (VRAM, ea = localAddress + offset) and MAIN (IO-mapped, via the
 * offset table). cellGcmResolveOffset guesses table-first, which breaks when
 * a title's IO region is large enough to cover the same page numbers as its
 * local allocations (gcm/cube: ioSize 16MB, FP ucode at local 0xB90000 --
 * table hit returned the empty command-buffer EA instead of VRAM). Callers
 * that KNOW the location (texture format bits, SET_SHADER_PROGRAM bits) must
 * use this. `local` != 0 -> local memory.
 *
 * A MAIN offset asks the IO table first. cellGcmResolveOffset would send it
 * to VRAM whenever the guest once derived a local offset in the same 1 MB
 * page number, and a title with both a large IO map and a full VRAM has
 * many such pages: Twisted Metal's menu fragment programs at IO 0x08B96040
 * and 0x0F75E800 and a G-buffer texture at IO 0x02A1F380 were read out of
 * VRAM -- texture bytes that decode as a NOP program, so the menu's UI drew
 * transparent black. An offset the IO table does not map keeps the old
 * guess. */
u32 cellGcmResolveLocated(int local, u32 offset)
{
    if (local)
        return s_config.localAddress + offset;
    const u32 ea = cellGcmResolveIO(offset);
    return ea ? ea : cellGcmResolveOffset(offset);
}

/* ---------------------------------------------------------------------------
 * Label / report / timestamp
 * -----------------------------------------------------------------------*/

/* NID: 0xF80196C1 */
u32* cellGcmGetLabelAddress(u8 index)
{
    if (index >= CELL_GCM_MAX_LABEL_COUNT) {
        printf("[cellGcmSys] WARNING: GetLabelAddress index %u out of range\n", index);
        return NULL;
    }
    { static int n = 0; if (n++ < 32)   /* TEMP */
        fprintf(stderr, "[cellGcmSys] GetLabelAddress(0x%X) -> 0x%08X\n", index,
                GCM_LABEL_GUEST_BASE + (u32)index * GCM_LABEL_STRIDE); }
    return (u32*)(uintptr_t)(GCM_LABEL_GUEST_BASE + (u32)index * GCM_LABEL_STRIDE);
}

/* NID: 0x8572ADE4 */
CellGcmReportData* cellGcmGetReportDataAddress(u32 index)
{
    if (index >= CELL_GCM_MAX_REPORT_COUNT) {
        printf("[cellGcmSys] WARNING: GetReportDataAddress index %u out of range\n", index);
        return NULL;
    }
    return &s_report_data[index];
}

/* NID: 0x97FC4B73 */
/* NID: 0x99D397AC. The value NV4097_GET_REPORT stored at this index (the
 * walker fills it). Unregistered, every call returned a faked 0. */
u32 cellGcmGetReport(u32 type, u32 index)
{
    { static unsigned n = 0;   /* unsigned: the periodic line keeps counting, and wrapping is defined */
      if (n++ < 8 || (n % 2000) == 0) printf("[cellGcmSys] GetReport(type=%u, index=%u) -> %u%c", type, index,
                          index < CELL_GCM_MAX_REPORT_COUNT ? s_report_data[index].value : 0u, 10); }
    if (index >= CELL_GCM_MAX_REPORT_COUNT) return 0;
    return s_report_data[index].value;
}

u64 cellGcmGetTimeStamp(u32 index)
{
    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    /*
     * On real hardware this reads the RSX timestamp for a given report index.
     * We return the host timestamp in nanoseconds as a reasonable approximation.
     */
    s_report_data[index].timestamp = get_timestamp_ns();
    return s_report_data[index].timestamp;
}

/* ---------------------------------------------------------------------------
 * Tile / Zcull configuration
 * -----------------------------------------------------------------------*/

/* NID: 0x0B4B62D5 */
s32 cellGcmSetTile(u8 index, u8 location, u32 offset, u32 size,
                   u32 pitch, u8 comp, u16 base, u8 bank)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (ps3_log_verbose())
        printf("[cellGcmSys] SetTile(index=%u, loc=%u, offset=0x%X, size=0x%X, pitch=%u)\n",
               index, location, offset, size, pitch);

    s_tiles[index].offset = offset;
    s_tiles[index].size   = size;
    s_tiles[index].pitch  = pitch;
    s_tiles[index].format = comp;
    s_tiles[index].base   = base;
    s_tiles[index].bank   = bank;
    /* SetTile binds too (as it does on RPCS3), so a
     * title that never calls BindTile still has its tiles in force. */
    s_tiles[index].bound  = pitch > 0;

    /* Build tile register value (simplified) */
    s_tiles[index].tile  = (location << 0) | (pitch << 8);
    s_tiles[index].limit = offset + size - 1;
    gcm_tile_publish(index);

    return CELL_OK;
}

/* NID: 0x06EDEA25 */
s32 cellGcmSetZcull(u8 index, u32 offset, u32 width, u32 height,
                    u32 cullStart, u32 zFormat, u32 aaFormat,
                    u32 zcullDir, u32 zcullFormat,
                    u32 sFunc, u32 sRef, u32 sMask)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (ps3_log_verbose())
        printf("[cellGcmSys] SetZcull(index=%u, offset=0x%X, %ux%u)\n",
               index, offset, width, height);

    s_zcull[index].offset      = offset;
    s_zcull[index].width       = width;
    s_zcull[index].height      = height;
    s_zcull[index].cullStart   = cullStart;
    s_zcull[index].zFormat     = zFormat;
    s_zcull[index].aaFormat    = aaFormat;
    s_zcull[index].zcullDir    = zcullDir;
    s_zcull[index].zcullFormat = zcullFormat;
    s_zcull[index].sFunc       = sFunc;
    s_zcull[index].sRef        = sRef;
    s_zcull[index].sMask       = sMask;
    s_zcull[index].bound       = 0;

    return CELL_OK;
}

/* NID: 0x2BB1F1E5 */
s32 cellGcmBindTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (ps3_log_verbose()) printf("[cellGcmSys] BindTile(index=%u)\n", index);
    s_tiles[index].bound = 1;
    gcm_tile_publish(index);
    return CELL_OK;
}

/* NID: 0x1F61F9D3 */
s32 cellGcmBindZcull(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (ps3_log_verbose()) printf("[cellGcmSys] BindZcull(index=%u)\n", index);
    s_zcull[index].bound = 1;
    return CELL_OK;
}

/* NID: 0x75843042 */
s32 cellGcmUnbindTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (ps3_log_verbose()) printf("[cellGcmSys] UnbindTile(index=%u)\n", index);
    s_tiles[index].bound = 0;
    gcm_tile_publish(index);
    return CELL_OK;
}

/* NID: 0xA093BE1C */
s32 cellGcmUnbindZcull(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    if (ps3_log_verbose()) printf("[cellGcmSys] UnbindZcull(index=%u)\n", index);
    s_zcull[index].bound = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Misc
 * -----------------------------------------------------------------------*/

/* NID: 0x107BF789
 * SDK prototype (cell/gcm.h): uint32_t cellGcmGetTiledPitchSize(const uint32_t size)
 * -- returns the pitch BY VALUE in r3 (no out-pointer!). The old signature here
 * took (size, u32* pitch-out) and returned a status code, so every caller got 0
 * / an error code as its "pitch" -- gcm/cube's `bne` on the result then skipped
 * its entire config+framebuffer-alloc block (GetConfiguration never ran, local
 * memory base stayed 0, AddressToOffset(0) auto-mapped a bogus IO alias, and the
 * FIFO teleported into it). Returns 0 only for size > max, like hardware. */
u32 cellGcmGetTiledPitchSize(u32 size)
{
    u32 r = 0;
    /* Smallest valid tiled pitch >= size (RSX supports only specific pitches). */
    if (size) {
        for (int i = 0; i < s_valid_pitch_count; i++) {
            if (s_valid_pitches[i] >= size) { r = s_valid_pitches[i]; break; }
        }
    }
    { static int _n=0; if (PS3_LOG_FIRST(_n, 4)) fprintf(stderr, "[cellGcmSys] GetTiledPitchSize(0x%X) -> 0x%X\n", size, r); }
    return r;
}

/* NID: 0xBC982946 */
void cellGcmSetDebugOutputLevel(u32 level)
{
    printf("[cellGcmSys] SetDebugOutputLevel(level=%u)\n", level);
    s_debug_level = level;
}

/* ---------------------------------------------------------------------------
 * Additional functions needed by Tokyo Jungle
 * -----------------------------------------------------------------------*/

/* Notify data area — similar to report data, 16 bytes per slot */

/* Notify data lives in the IO page 0xF1 (IO 0x0F100000 + index * 0x40), the
 * page NV4097_NOTIFY writes {timestamp, 0} into. This returned a HOST pointer,
 * so the guest wrote its "pending" flags through a truncated address and the
 * RSX had nothing to clear: Twisted Metal's SpuPostFX thread waits for that
 * clear, so post-processing never ran and the frame label it releases never
 * moved. NULL when the title has not mapped the page, as libgcm does. */
void* cellGcmGetNotifyDataAddress(u32 index)
{
    u32 ea = gcm_io2ea(0x0F100000u);
    if (index >= 256 || !ea) return NULL;
    return (void*)(uintptr_t)(ea + index * 0x40u);
}

/* Timestamp location — returns CELL_GCM_LOCATION_LOCAL or MAIN */
/* The Location suffix names an ARGUMENT, not an out-parameter: it is the
 * caller saying which memory the report lives in, CELL_GCM_LOCATION_LOCAL or
 * _MAIN, exactly as cellGcmGetReportDataLocation and
 * cellGcmGetReportDataAddressLocation take it three hundred lines below. This
 * one alone was declared u32* and treated the value as a guest address to
 * write the location INTO, which inverts the parameter and loses the return.
 *
 * A title passing CELL_GCM_LOCATION_MAIN therefore had a 1 taken for an
 * effective address, and vm_write32 stored four bytes at guest address 1.
 * Yakuza: Dead Souls does that during display setup and dies there.
 *
 * It returns the timestamp, like cellGcmGetTimeStamp, whose body this is with
 * a location the report table does not distinguish. */
u64 cellGcmGetTimeStampLocation(u32 index, u32 location)
{
    (void)location;

    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    s_report_data[index].timestamp = get_timestamp_ns();
    return s_report_data[index].timestamp;
}

/* SetTileInfo — alternative to SetTile with same parameters */
s32 cellGcmSetTileInfo(u8 index, u8 location, u32 offset, u32 size,
                       u32 pitch, u8 comp, u16 base, u8 bank)
{
    /* Delegates to existing SetTile */
    return cellGcmSetTile(index, location, offset, size, pitch, comp, base, bank);
}

/* Default FIFO size — configures command buffer size before init */
static u32 s_default_fifo_size = 0x40000; /* 256KB default */

s32 cellGcmSetDefaultFifoSize(u32 size)
{
    printf("[cellGcmSys] SetDefaultFifoSize(0x%X)\n", size);
    s_default_fifo_size = size;
    return CELL_OK;
}

/* Internal flip commands — called directly by some games */
/* libgcm's internal exports pass the command context FIRST -- taking
 * bufferId as arg1 made the range check eat the context pointer, so the
 * flip counter never advanced (wave: presents free-ran 4x per frame,
 * layout flashing/zooming). */
/* NID 0x21397818 is gcmSetFlipCommand (PSL1GHT libgcm_sys exports.h) -- it
 * was misassigned to cellGcmGetLabelAddress (real NID 0xF80196C1), so every
 * import-based flip (LBP: cellGcmSetFlip -> stub 0x7482FC(ctx, id)) landed
 * in the label getter and no flip was EVER issued: the intro-movie pump ran,
 * drew, "flipped" into the wrong function, and the screen stayed black. */
/* NID: 0x21397818 */
s32 _cellGcmSetFlipCommand(void* ctx, u32 bufferId)
{
    if (gcm_flip_into_fifo((u32)(uintptr_t)ctx, bufferId))
        return gcm_flip_request(bufferId, 1);
    return cellGcmSetFlipCommand(bufferId);
}

/* NID: 0xD8F88E1A */
/* libgcm writes this into the context: NV406E SEMAPHORE_OFFSET and
 * SEMAPHORE_ACQUIRE for the label, then the flip, so the RSX flips once the
 * label holds the value. The import used to write the label itself, from the
 * PPU, and flip at call time: whoever was meant to write the label was
 * overruled, and the flip did not wait for anything. Twisted Metal flips this
 * way on its main context. Queue it the same way as _cellGcmSetFlipCommand,
 * and fall back to the immediate form when the context is not a mapped command
 * buffer or has no room. */
s32 _cellGcmSetFlipCommandWithWaitLabel(void* ctx, u32 bufferId,
                                        u32 labelIndex, u32 labelValue)
{
    const u32 c = (u32)(uintptr_t)ctx;
    if (c && labelIndex < CELL_GCM_MAX_LABEL_COUNT &&
        bufferId < CELL_GCM_MAX_DISPLAY_BUFFER_NUM && s_display_buffer_set[bufferId]) {
        const int room = gcm_ctx_room(c, 16 + 8);
        const u32 cur = vm_read32(c + 8);
        if (room && gcm_ea2io(cur) != 0xFFFFFFFFu) {
            vm_write32(cur + 0,  0x00040064u);   /* SEMAPHORE_OFFSET  */
            vm_write32(cur + 4,  labelIndex * GCM_LABEL_STRIDE);
            vm_write32(cur + 8,  0x00040068u);   /* SEMAPHORE_ACQUIRE */
            vm_write32(cur + 12, labelValue);
            vm_write32(c + 8, cur + 16);
            if (gcm_flip_into_fifo(c, bufferId))
                return gcm_flip_request(bufferId, 1);
            vm_write32(c + 8, cur);              /* no room for the flip */
        }
    }
    return cellGcmSetFlipCommandWithWaitLabel(bufferId, labelIndex, labelValue);
}

/* ---------------------------------------------------------------------------
 * Additional functions (RPCS3 parity)
 * -----------------------------------------------------------------------*/

/* FIFO command buffer callback — called when put pointer wraps.
 * In recomp we don't have a real GPU consuming FIFO, so this is a no-op. */
s32 cellGcmCallback(void* context, u32 count)
{
    (void)context;
    (void)count;
    return CELL_OK;
}

/* Map RSX local memory — returns the base address and size of local VRAM */
s32 cellGcmMapLocalMemory(u32* address, u32* size)
{
    if (!address || !size)
        return CELL_GCM_ERROR_INVALID_VALUE;

    /* Guest out-params, like every other pointer parameter in this file. */
    vm_write32((uint32_t)(uintptr_t)address, s_config.localAddress);
    vm_write32((uint32_t)(uintptr_t)size,    s_config.localSize);

    printf("[cellGcmSys] MapLocalMemory(address=0x%08X, size=0x%X)\n",
           s_config.localAddress, s_config.localSize);
    return CELL_OK;
}

/* Shutdown RSX — clear all state */
void cellGcmTerminate(void)
{
    printf("[cellGcmSys] Terminate\n");

    s_gcm_initialized = 0;
    s_flip_mode   = CELL_GCM_DISPLAY_VSYNC;
    s_flip_status = CELL_GCM_FLIP_STATUS_DONE;
    s_debug_level = CELL_GCM_DEBUG_LEVEL0;
    s_vblank_count = 0;
    s_io_map_reserved = 0;
    s_default_fifo_mode = 0;
    GCM_USER_STORE(0);
    GCM_USER_PENDING_STORE(0);

    memset(s_display_buffers, 0, sizeof(s_display_buffers));
    memset(s_display_buffer_set, 0, sizeof(s_display_buffer_set));
    memset(&s_config, 0, sizeof(s_config));
    memset(&s_control, 0, sizeof(s_control));
    memset(s_io_mappings, 0, sizeof(s_io_mappings));
    __atomic_store_n(&s_io_mapping_hw, 0, __ATOMIC_RELAXED);
    memset(s_tiles, 0, sizeof(s_tiles));
    gcm_tiles_publish();
    memset(s_zcull, 0, sizeof(s_zcull));
    memset(s_report_data, 0, sizeof(s_report_data));
    s_report_dma = 0xFEED0000u;
    memset(s_labels, 0, sizeof(s_labels));
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));

    s_flip_handler     = NULL;
    s_vblank_handler   = NULL;
    s_user_handler     = NULL;
    s_second_v_handler = NULL;
    s_graphics_handler = NULL;
    s_queue_handler    = NULL;
    s_local_mem_allocated = 0;
    s_io_mapping_count = 0;
    /* Unmapped = 0xFFFF. The tables are static (zero-initialized), so without
     * this every unmapped EA page silently aliased io page 0 (and vice versa),
     * producing plausible-but-wrong offsets instead of a translation failure. */
    memset(s_io_address_table, 0xFF, sizeof(s_io_address_table));
    memset(s_ea_address_table, 0xFF, sizeof(s_ea_address_table));
    s_current_display_buffer_id = 0;
    s_last_flip_time = 0;
}

/* Return remaining IO map space (256MB total IO space minus already mapped) */
u32 cellGcmGetMaxIoMapSize(void)
{
    /* RSX has a 256MB IO address window */
    u32 total_io = 256 * 1024 * 1024;
    u32 used = 0;

    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        if (s_io_mappings[i].active)
            used += s_io_mappings[i].size;
    }

    return (used < total_io) ? (total_io - used) : 0;
}

/* Reserve IO map space (pre-allocation for future mappings) */
s32 cellGcmReserveIoMapSize(u32 size)
{
    u32 max_size = cellGcmGetMaxIoMapSize();
    if (size > max_size - s_io_map_reserved)
        return CELL_GCM_ERROR_FAILURE;

    s_io_map_reserved += size;
    return CELL_OK;
}

/* Unreserve IO map space */
s32 cellGcmUnreserveIoMapSize(u32 size)
{
    if (size > s_io_map_reserved)
        return CELL_GCM_ERROR_FAILURE;

    s_io_map_reserved -= size;
    return CELL_OK;
}

/* Return incrementing VBlank counter */
u32 cellGcmGetVBlankCount(void)
{
    /* Approximate: increment each time queried (games use this for timing) */
    return s_vblank_count++;
}

/* Return tile info for a given index */
CellGcmTileInfo* cellGcmGetTileInfo(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT) {
        printf("[cellGcmSys] WARNING: GetTileInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_tiles[index];
}

/* Return zcull info for a given index */
CellGcmZcullInfo* cellGcmGetZcullInfo(u8 index)
{
    if (index >= CELL_GCM_MAX_ZCULL_COUNT) {
        printf("[cellGcmSys] WARNING: GetZcullInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_zcull[index];
}

/* Return display buffer info by index */
CellGcmDisplayInfo* cellGcmGetDisplayInfo(u32 index)
{
    if (index >= CELL_GCM_MAX_DISPLAY_BUFFER_NUM) {
        printf("[cellGcmSys] WARNING: GetDisplayInfo index %u out of range\n", index);
        return NULL;
    }
    return &s_display_buffers[index];
}

/* Set default FIFO mode (before init) */
void cellGcmInitDefaultFifoMode(s32 mode)
{
    printf("[cellGcmSys] InitDefaultFifoMode(mode=%d)\n", mode);
    s_default_fifo_mode = mode;
}

/* Set command buffer to defaults (reset put/get pointers) */
void cellGcmSetDefaultCommandBuffer(void)
{
    printf("[cellGcmSys] SetDefaultCommandBuffer\n");
    s_control.put = 0;
    s_control.get = 0;
    s_control.ref = 0;

    /* On hardware this re-points gCellGcmCurrentContext at the default context
     * cellGcmInit built. Zeroing a host-side struct is not that: a title that
     * calls it to go back to the big default buffer stays on whatever smaller
     * segment it had switched to.
     *
     * GCM_DEFAULT_CTX_REPOINT=1 does the real thing -- write our context's EA
     * into the guest variable cellGcmInit's ctx_out pointed at, and rewind that
     * context. Off by default because a title managing its own segment chain
     * may hold pointers into the old one; this exists to be measured, not
     * assumed.
     *
     * Measured once now, on Virtua Fighter 5, which is the case this was
     * written for. VF5's AMGL keeps its own command buffers (it repoints
     * gCellGcmCurrentContext at a 512 KB segment of its own inside the 4 MB it
     * maps) and calls this entry to recover when one fills. Getting a host-side
     * struct zeroed instead leaves it on the exhausted segment, so it allocates
     * another, fills that, and asks again:
     *
     *     [AMGL]:[ERROR] Command Buffer Overflow!   x91, 636 calls to here
     *
     * With the repoint: **0 overflows**, and the command packets reaching the
     * draw engine go from 12,756 to 15,097 over the same five minutes. Still
     * one title's evidence, so still opt-in -- but it is no longer unmeasured,
     * and a port whose title manages its own segments should try it. */
    if (getenv("GCM_DEFAULT_CTX_REPOINT") && s_gcm_ctx_out_ea && s_gcm_context_ea) {
        vm_write32(s_gcm_context_ea + 0x8, vm_read32(s_gcm_context_ea + 0x0));
        vm_write32(s_gcm_ctx_out_ea, s_gcm_context_ea);
        printf("[cellGcmSys] SetDefaultCommandBuffer: repointed "
               "gCellGcmCurrentContext@0x%08X -> 0x%08X\n",
               s_gcm_ctx_out_ea, s_gcm_context_ea);
    }
}

/* Debug dump — no-op in recomp */
void cellGcmDumpGraphicsError(void)
{
    printf("[cellGcmSys] DumpGraphicsError (no-op)\n");
}

/* Default command word size: 0x400 (1024) words */
u32 cellGcmGetDefaultCommandWordSize(void)
{
    return 0x400;
}

/* Default segment word size: 0x100 (256) words */
u32 cellGcmGetDefaultSegmentWordSize(void)
{
    return 0x100;
}

/* Immediate flip — perform flip right now */
s32 cellGcmSetFlipImmediate(u32 bufferId)
{
    printf("[cellGcmSys] SetFlipImmediate(bufferId=%u)\n", bufferId);
    return cellGcmSetFlipCommand(bufferId);
}

/* Set flip status directly */
void cellGcmSetFlipStatus(u32 status)
{
    s_flip_status = status;
}

/* Store graphics handler callback */
void cellGcmSetGraphicsHandler(CellGcmGraphicsHandler handler)
{
    printf("[cellGcmSys] SetGraphicsHandler(%p)\n", (void*)(size_t)handler);
    s_graphics_handler = handler;
}

/* Store queue handler callback */
void cellGcmSetQueueHandler(CellGcmQueueHandler handler)
{
    printf("[cellGcmSys] SetQueueHandler(%p)\n", (void*)(size_t)handler);
    s_queue_handler = handler;
}

/* Set second V frequency */
void cellGcmSetSecondVFrequency(u32 freq)
{
    printf("[cellGcmSys] SetSecondVFrequency(%u)\n", freq);
    s_second_v_frequency = freq;
}

/* Set VBlank frequency */
void cellGcmSetVBlankFrequency(u32 freq)
{
    printf("[cellGcmSys] SetVBlankFrequency(%u)\n", freq);
    s_vblank_frequency = freq;
}

/* Store user command value */
void cellGcmSetUserCommand(u32 cmd)
{
    GCM_USER_STORE(cmd);
}

/* Called when a FIFO consumer retires a user-interrupt method. Publishing
 * the cause and pending marker is atomic; guest code runs later in the pump.
 * Like the driver cause register, multiple pending commands coalesce. */
void cellGcmQueueUserCommand(u32 cmd)
{
    GCM_USER_STORE(cmd);
    GCM_USER_PENDING_STORE((1ULL << 32) | cmd);
#ifdef _WIN32
    gcm_pump_wake();
#endif
}

/* Invalidate a tile region (unbind + clear) */
s32 cellGcmSetInvalidateTile(u8 index)
{
    if (index >= CELL_GCM_MAX_TILE_COUNT)
        return CELL_GCM_ERROR_INVALID_VALUE;

    printf("[cellGcmSys] SetInvalidateTile(index=%u)\n", index);

    s_tiles[index].bound = 0;
    memset(&s_tiles[index], 0, sizeof(CellGcmTileInfo));
    return CELL_OK;
}

/* EA IO address remap — stub, sorting not needed in recomp */
void cellGcmSortRemapEaIoAddress(void)
{
    /* No-op: IO address remapping not required for recomp */
}

/* Report data with location parameter */
CellGcmReportData* cellGcmGetReportDataAddressLocation(u32 index, u32 location)
{
    (void)location;  /* We only have one report area */

    if (index >= CELL_GCM_MAX_REPORT_COUNT) {
        printf("[cellGcmSys] WARNING: GetReportDataAddressLocation index %u out of range\n", index);
        return NULL;
    }
    return &s_report_data[index];
}

/* Get report value at index with location */
u32 cellGcmGetReportDataLocation(u32 index, u32 location)
{
    (void)location;

    if (index >= CELL_GCM_MAX_REPORT_COUNT)
        return 0;

    return s_report_data[index].value;
}

/* ---------------------------------------------------------------------------
 * VRAM upload registry
 *
 * A title whose texture uploads land at an address that does not match the
 * offset it later programs into SET_TEXTURE_OFFSET leaves the sampler reading
 * untouched memory. Recording what was uploaded lets the texture path find the
 * real bytes by size instead of trusting the offset. Diagnostic bridge: it is
 * a lookup, not a fix for the offset bookkeeping itself.
 * -----------------------------------------------------------------------*/
#define RSX_UPLOAD_LOG 256
static struct { u32 dst, size; int claimed; } s_uploads[RSX_UPLOAD_LOG];
static u32 s_upload_n;

void rsx_note_vram_upload(u32 dst_ea, u32 size)
{
    if (!size) return;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].dst     = dst_ea;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].size    = size;
    s_uploads[s_upload_n % RSX_UPLOAD_LOG].claimed = 0;
    s_upload_n++;
}

/* OLDEST unclaimed upload of exactly `want` bytes, claimed on return. Matching
 * by size alone hands every same-sized surface the same image; consuming them in
 * order pairs the Nth bind of a size with the Nth upload of that size, which is
 * the order a title loads and then draws its materials in. Returns 0 if none. */
u32 rsx_find_vram_upload(u32 want)
{
    u32 n = s_upload_n < RSX_UPLOAD_LOG ? s_upload_n : RSX_UPLOAD_LOG;
    u32 first = s_upload_n > RSX_UPLOAD_LOG ? s_upload_n - RSX_UPLOAD_LOG : 0;
    for (u32 i = 0; i < n; i++) {
        u32 idx = (first + i) % RSX_UPLOAD_LOG;
        if (s_uploads[idx].size == want && !s_uploads[idx].claimed) {
            s_uploads[idx].claimed = 1;
            return s_uploads[idx].dst;
        }
    }
    return 0;
}

/* Let the same pairing repeat next frame. */
void rsx_reset_upload_claims(void)
{
    for (u32 i = 0; i < RSX_UPLOAD_LOG; i++) s_uploads[i].claimed = 0;
}

/* ---------------------------------------------------------------------------
 * sys_rsx_* bridge (libs/video/sys_rsx.c)
 *
 * A PS3 firmware module links libgcm statically and drives RSX through the lv2
 * syscalls instead of importing cellGcmSys, so none of the HLE entry points above
 * ever run. Everything the FIFO walker needs is still here -- it just has to be
 * reachable from the syscall layer. These four accessors are that surface; the
 * walker, the method decoder and rsx_live_draw are untouched.
 * -----------------------------------------------------------------------*/

/* Bring the GCM state up the way cellGcmInit would, minus the IO window (the
 * driver maps that itself with sys_rsx_context_iomap). Returns the guest base of
 * RSX local memory, which is what sys_rsx_memory_allocate hands back. */
u32 cellGcm_syscall_bringup(u32 local_size)
{
    if (!s_gcm_initialized)
        cellGcmInit(0x10000, 0, 0);
    if (local_size)
        s_config.localSize = local_size;
    s_gcm_syscall_mode = 1;
    return s_config.localAddress;
}

/* Guest EA of the put/get/ref triple. The driver gets this as
 * sys_rsx_context_allocate's lpar_dma_control + 0x40 (verified in the image:
 * `lwz r3,0x18(r9)` / `addi r3,r3,64`), so the syscall returns this minus 0x40
 * and the driver's own flushes land exactly where the walker reads. */
u32 cellGcm_control_guest_addr(void) { return GCM_CONTROL_GUEST_ADDR; }

/* sys_rsx_context_iomap / iounmap: the same 1MB-page offset table
 * cellGcmMapEaIoAddress fills, which is what gcm_io2ea() and every offset
 * resolution read. */
void cellGcm_syscall_iomap(u32 ea, u32 io, u32 size)
{
    populate_offset_table(ea, io, size);
    /* A free slot, not s_io_mappings[count]: an unmap leaves a hole, and the
     * count then indexes a live slot. */
    IoMapping* m = find_free_mapping();
    if (m) {
        m->ea = ea; m->io = io; m->size = size; m->active = 1;
        s_io_mapping_count++;
    }
    if (!s_config.ioSize) { s_config.ioAddress = ea; s_config.ioSize = size; }
}

void cellGcm_syscall_iounmap(u32 io, u32 size)
{
    u32 page = io >> 20;
    u32 ea = (page < 65536 && s_ea_address_table[page] != 0xFFFF)
             ? ((u32)s_ea_address_table[page] << 20) : 0;
    if (ea) clear_offset_table(ea, io, size);
}

/* sys_rsx_context_attribute(0x001): the driver's explicit FIFO reset. Move the
 * walker with it -- leaving s_fifo_getoff where it was makes the next drain walk
 * from a stale offset through whatever the driver has since overwritten. */
void cellGcm_syscall_set_fifo(u32 put, u32 get)
{
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, put);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, get);
    s_fifo_getoff  = get;
    s_fifo_calloff = 0;
}
