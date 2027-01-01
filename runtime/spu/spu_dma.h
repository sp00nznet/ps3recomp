/*
 * ps3recomp - SPU DMA engine (MFC)
 *
 * The Memory Flow Controller (MFC) handles DMA transfers between an SPU's
 * 256 KB local store and the main memory (EA space).  Each SPU has a 16-entry
 * MFC command queue.
 *
 * Supported operations:
 *   - DMA get/put  (local store <-> main memory)
 *   - DMA list commands (scatter/gather)
 *   - Tag group management and synchronization
 *   - Barrier and fence
 */

#ifndef SPU_DMA_H
#define SPU_DMA_H

#include "spu_context.h"
#include "../../include/ps3emu/log_first.h"
#include "../../include/ps3emu/ps3_trace.h"   /* PS3RECOMP_TRACE: tag-status waits */
#include "spu_coherency.h"
#include "../memory/vm_guard_hooks.h"
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdio.h>
#include "../platform/win32_compat.h"

#ifdef __cplusplus
extern "C" {
#endif

extern uint8_t* vm_base;

/* Guard against a guest DMA whose effective address lands in reserved-but-
 * uncommitted guest memory (the 4 GB VM is MEM_RESERVE; only main mem / RSX /
 * SPU / lv2-heap / stack pages are committed). A garbage EA must be treated
 * as a failed DMA, NOT crash the host emulator with an access violation.
 * Queries the page state and demand-commits on first touch; the whole
 * [ea, ea+size) range must be committed and accessible.
 * Returns 1 if the range is safe to memcpy. */
static inline int mfc_ea_range_committed(uint64_t ea, uint32_t size)
{
    /* The VM reserves the full 32-bit guest space but only commits specific
     * regions (main mem, stack, RSX). A DMA to an uncommitted page must
     * commit it on demand rather than crash. A bitmap caches the per-64K-page
     * committed state so the steady-state cost is two bit tests; only a first
     * touch per page pays the VirtualQuery syscall. */
    uint32_t e = (uint32_t)ea;
    if (size == 0) return 0;
    if ((uint64_t)e + (uint64_t)size > 0x100000000ull) return 0;   /* past 4 GB */
    if (!vm_base) return 0;
    /* A 4 KiB PROT_NONE guard page can sit inside a 64 KiB page whose base is
     * readable, invisible to a query at the 64 KiB boundary. Reject any range
     * crossing one before the bitmap or demand-commit path can touch it. */
    if (vm_guard_range_has(e, e + size - 1u)) return 0;
    /* Committed-page bitmap as a self-healing CACHE of VirtualQuery. The
     * demand-commit fault handler seeds it, but regions the host commits
     * directly (the D3D12 backend's VRAM window never faults) start unseeded
     * -- treating the bitmap as authoritative rejected every Bink decode DMA
     * (green movie). On a miss, fall back to ONE VirtualQuery and remember
     * the answer: first touch per 64K page pays the syscall, steady state is
     * two bit tests. (The all-syscall version was 94 CPU-s per 50 s run.) */
    { extern uint8_t g_vm_page_bitmap[65536 / 8];
      uint32_t last = e + size - 1;
      uint32_t pg[2] = { e >> 16, last >> 16 };
      for (int i = 0; i < (pg[0] == pg[1] ? 1 : 2); i++) {
          if ((g_vm_page_bitmap[pg[i] >> 3] >> (pg[i] & 7)) & 1) continue;
          MEMORY_BASIC_INFORMATION mbi;
          uint8_t* p = vm_base + ((uintptr_t)pg[i] << 16);
          if (VirtualQuery(p, &mbi, sizeof mbi) == 0) return 0;
          if (mbi.State != MEM_COMMIT) {
              if (!VirtualAlloc(p, 0x10000, MEM_COMMIT, PAGE_READWRITE)) return 0;
          } else if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) {
              return 0;
          }
          g_vm_page_bitmap[pg[i] >> 3] |= (uint8_t)(1u << (pg[i] & 7));
      }
    }
    return 1;
}

/* MFC queue depth */
#define MFC_QUEUE_DEPTH     16

/* Maximum DMA transfer size per element */
#define MFC_MAX_DMA_SIZE    (16 * 1024)

/* ---------------------------------------------------------------------------
 * MFC command entry
 * -----------------------------------------------------------------------*/
typedef struct mfc_cmd {
    uint32_t lsa;       /* Local store address */
    uint64_t ea;        /* Effective (main memory) address: EAH << 32 | EAL */
    uint32_t size;      /* Transfer size in bytes */
    uint32_t tag;       /* Tag group ID (0-31) */
    uint32_t cmd;       /* Command opcode (MFC_PUT_CMD, MFC_GET_CMD, etc.) */

    /* Status */
    int      active;    /* 1 = pending, 0 = completed/free */
} mfc_cmd;

/* DMA list element (used by PUTL/GETL) */
typedef struct mfc_list_element {
    /* In PS3 memory these are big-endian:
     *   bits  0-14 : reserved (notify/stall flags in upper halfword)
     *   bit   15   : stall-and-notify
     *   bits 16-31 : transfer size (low 16 bits)
     *   bits 32-63 : effective address low 32 bits
     */
    uint32_t size_and_flags;
    uint32_t eal;
} mfc_list_element;

/* ---------------------------------------------------------------------------
 * MFC DMA engine state
 * -----------------------------------------------------------------------*/
typedef struct mfc_engine {
    mfc_cmd     queue[MFC_QUEUE_DEPTH];
    uint32_t    queue_count;

    /* Per-tag completion tracking (bitmask: bit N = tag N completed) */
    uint32_t    tag_completed;
} mfc_engine;

/* External: pointer to host mapping of PS3 main memory.
 * Must be set by the VM manager before any DMA. */
extern uint8_t* vm_base;

/* ---------------------------------------------------------------------------
 * Initialization
 * -----------------------------------------------------------------------*/
static inline void mfc_engine_init(mfc_engine* mfc)
{
    memset(mfc, 0, sizeof(*mfc));
    mfc->tag_completed = 0xFFFFFFFF; /* all tags idle = completed */
}

/* ---------------------------------------------------------------------------
 * Core DMA transfer (synchronous for recompiled code)
 *
 * In real hardware this would be asynchronous.  For a static recompiler the
 * DMA is executed immediately; the tag status is updated after completion.
 * -----------------------------------------------------------------------*/

static inline int mfc_is_get(uint32_t cmd)
{
    return (cmd & 0x40) != 0; /* GET family has bit 6 set */
}

static inline int mfc_is_put(uint32_t cmd)
{
    return (cmd & 0x20) != 0 && !mfc_is_get(cmd);
}

static inline int mfc_is_list(uint32_t cmd)
{
    return (cmd & 0x04) != 0; /* list variants have bit 2 set */
}

static inline int mfc_is_barrier(uint32_t cmd)
{
    return (cmd & 0x01) != 0; /* barrier variants have bit 0 set */
}

static inline int mfc_is_fence(uint32_t cmd)
{
    return (cmd & 0x02) != 0; /* fence variants have bit 1 set */
}

/* PS3RECOMP_SPU_PUT_WATCH=<hex EA> (opt-in diagnostic, numbers only): report
 * every PUT, list-element PUT or SDCRZ whose guest range covers that word,
 * before it lands, with the issuing SPU, its image, pc and link, the resident
 * code image that pc lies in, the command and range, and the word's old and
 * new value. SPU_WATCHEA is checked once per submitted command, so the
 * elements of a DMA list escape it; this runs per transfer. Capped at 20000
 * reports. Unset, the transfer path tests one cached zero. */
#if defined(__GNUC__)
__attribute__((noinline, cold, unused))   /* unused: not every includer transfers */
#endif
static void spu_put_watch_hit(const spu_context* spu, uint32_t lsa, uint64_t ea, uint32_t size,
                              uint32_t cmd, uint32_t watch)
{
    static volatile LONG s_hits = 0;   /* saturates at the cap */
    if (InterlockedIncrement(&s_hits) > 20000) { InterlockedExchange(&s_hits, 20001); return; }
    const uint32_t off = watch - (uint32_t)ea;
    const uint8_t* now = vm_base + watch;
    const uint32_t before = (uint32_t)now[0] << 24 | (uint32_t)now[1] << 16 | (uint32_t)now[2] << 8 | now[3];
    uint32_t after = 0;
    if ((cmd & 0xFFFFu) != MFC_SDCRZ_CMD) {
        const uint8_t* src = spu->ls + ((lsa + off) & SPU_LS_MASK);
        after = (uint32_t)src[0] << 24 | (uint32_t)src[1] << 16 | (uint32_t)src[2] << 8 | src[3];
    }
    int code_image = 0;
    const uint32_t pc = spu->pc & SPU_LS_MASK;
    for (unsigned i = 0; i < 4; ++i)
        if (spu->resident_code[i].image_id && pc >= spu->resident_code[i].lsa &&
            pc - spu->resident_code[i].lsa < spu->resident_code[i].size) {
            code_image = spu->resident_code[i].image_id;
            break;
        }
    extern unsigned long long ps3_ms_now(void);
    fprintf(stderr, "[spu-put-watch] t_ms=%llu spu=%u image=%d pc=0x%05X lr=0x%05X code_image=%d "
                    "cmd=0x%02X ea=0x%08X lsa=0x%05X size=%u word=0x%08X before=0x%08X after=0x%08X\n",
            ps3_ms_now(), spu->spu_id, spu->image_id, pc, spu->gpr[0]._u32[0] & SPU_LS_MASK, code_image,
            cmd & 0xFFu, (uint32_t)ea, lsa & SPU_LS_MASK, size, watch, before, after);
}

/*
 * Execute a single DMA transfer between local store and main memory.
 * Returns 0 on success, -1 on error.
 */
static inline int mfc_do_transfer(spu_context* spu, uint32_t lsa, uint64_t ea,
                                   uint32_t size, uint32_t cmd)
{
    { static uint32_t s_pw = 1u;   /* 1: not read yet, 0: off, else the watched word */
      if (s_pw == 1u) { const char* e = getenv("PS3RECOMP_SPU_PUT_WATCH");
                        s_pw = e && *e ? (uint32_t)strtoul(e, 0, 16) & ~3u : 0u; }
      if (s_pw && (mfc_is_put(cmd) || (cmd & 0xFFFFu) == MFC_SDCRZ_CMD) &&
          !(ea >> 32) && (uint32_t)ea <= s_pw && s_pw - (uint32_t)ea < size)
          spu_put_watch_hit(spu, lsa, ea, size, cmd, s_pw);
      /* SPU_PUTLOG=<n> (opt-in): report the first n guest-memory writes whatever
       * their address. SPU_PUT_WATCH answers "does anything write HERE"; this
       * answers the opposite question -- "what does this SPU write at all", so a
       * write that should have happened and did not becomes visible by its
       * absence. */
      { static long s_pl = -2;
        if (s_pl == -2) { const char* e = getenv("SPU_PUTLOG");
                          s_pl = (e && *e) ? atol(e) : -1; }
        if (s_pl > 0 && !(ea >> 32) && (mfc_is_put(cmd) || (cmd & 0xFFFFu) == MFC_SDCRZ_CMD)) {
            static long s_n = 0;
            if (s_n < s_pl) {
                s_n++;
                fprintf(stderr, "[putlog] spu=%u img=%d pc=0x%05X lr=0x%05X"
                                " cmd=0x%02X ea=0x%08X lsa=0x%05X size=%u%c",
                        spu->spu_id, spu->image_id, spu->pc & SPU_LS_MASK,
                        spu->gpr[0]._u32[0] & SPU_LS_MASK, cmd & 0xFFu,
                        (uint32_t)ea, lsa & SPU_LS_MASK, size, 10);
            }
        } }
      /* SPU_GETWATCH=<hex EA> (opt-in): report every GET whose guest range
       * covers that word -- the read-side counterpart of SPU_PUTLOG. It answers
       * "did this SPU ever DMA that structure in", which is how you tell "the
       * SPU saw the data and ignored it" from "the SPU never asked for it". */
      { static uint32_t s_gw = 1u;   /* as s_pw; a long is 32 bits on Windows, so EAs >= 2 GB were negative */
        if (s_gw == 1u) { const char* e = getenv("SPU_GETWATCH");
                          s_gw = e && *e ? (uint32_t)strtoul(e, 0, 16) & ~3u : 0u; }
        if (s_gw && mfc_is_get(cmd) && !(ea >> 32)
            && (uint32_t)ea <= s_gw && s_gw - (uint32_t)ea < size) {
            static int s_n = 0;
            if (PS3_LOG_FIRST(s_n, 400)) {
                fprintf(stderr, "[getwatch] img=%d pc=0x%05X lr=0x%05X cmd=0x%02X"
                                " ea=0x%08X lsa=0x%05X size=%u%c",
                        spu->image_id, spu->pc & SPU_LS_MASK,
                        spu->gpr[0]._u32[0] & SPU_LS_MASK, cmd & 0xFFu,
                        (uint32_t)ea, lsa & SPU_LS_MASK, size, 10);
            }
        } } }
    /* Upper16 command-channel bits carry replacement/transfer class IDs. */
    if ((cmd & 0xFFFFu) == MFC_SDCRZ_CMD) {
        /* CBEA 1.02 section 7.7.3: SDCRZ writes zeros in EA space, without an
         * LSA operand. Storage-control alignment is implementation-specific
         * (table 7-6); currently support whole 128-byte blocks, up to 16 KiB.
         * Reject other forms visibly instead of applying ordinary LS DMA
         * validation or claiming an unsupported command completed. */
        if (!size || size > MFC_MAX_DMA_SIZE || (size & 127u) || (ea & 127u) ||
            (ea >> 32) || !mfc_ea_range_committed(ea, size)) {
            fprintf(stderr, "[mfc] REJECTED SDCRZ range: ea=0x%016llX size=%u\n",
                    (unsigned long long)ea, size);
            return -1;
        }
        /* Storage controls impose a barrier in their tag group. Ordinary
         * transfers finish synchronously, but a stalled list does not. This
         * engine cannot execute SDCRZ ahead of that still-pending transfer. */
        if (spu->list_stall_mask & (1u << (spu->mfc_tag & 31u))) {
            fprintf(stderr, "[mfc] REJECTED SDCRZ behind stalled tag %u\n",
                    spu->mfc_tag & 31u);
            return -1;
        }
        /* Serialize zeroing with reservation compare-and-commit. Notify each
         * touched line even for a zero-to-zero write: byte comparisons alone
         * cannot detect that a peer's reservation was lost. Issuer exclusion
         * follows the existing plain-MFC-write model; issuer reservation
         * behavior for storage controls is not separately modeled here. */
        spu_lockline_lock();
        memset(vm_base + (uint32_t)ea, 0, size);
        for (uint32_t offset = 0; offset < size; offset += 128u)
            spu_coh_notify_write_except((uint32_t)ea + offset, spu);
        spu_lockline_unlock();
        return 0;
    }
    /* SPU_DMA_WATCH=<hex>: report any transfer whose destination RANGE covers
     * this guest address. A DMA landing in the loaded ELF image is always a
     * bug, and it is invisible to the sampling traces -- YDKJ had an SPU job
     * writing over the title's own OPD table at 0x00530D78, which turned
     * every call through it into "code 0x00000000 not registered". */
    { static long s_w = -1; if (s_w < 0) { const char* e = getenv("SPU_DMA_WATCH");
        s_w = e && *e ? (long)strtoul(e, 0, 16) : 0; }
      /* Treat the value as the END of a watched window starting at 0x10000:
       * the whole loaded ELF image. Any SPU DMA into the image is a bug, and
       * a single stray one is invisible to the sampling traces. */
      if (s_w && (uint32_t)ea < (uint32_t)s_w && (uint32_t)ea + size > 0x10000u) {
          static int _n = 0;
          if (PS3_LOG_FIRST(_n, 64))
              fprintf(stderr, "[dma-watch] pc=0x%05X cmd=0x%X lsa=0x%05X ea=0x%08X"
                              " size=%u covers 0x%08X\n",
                      (uint32_t)spu->pc & SPU_LS_MASK, cmd, lsa, (uint32_t)ea, size,
                      (uint32_t)s_w); } }
    /* SPU_DMA_RANGE=<lo>-<hi> (hex EAs): log transfers touching [lo,hi), first
     * 64 -- who reads or writes a buffer the RSX shares with the SPUs. */
    { static uint32_t s_lo = 1, s_hi;
      if (s_lo == 1) { const char* e = getenv("SPU_DMA_RANGE"); s_lo = 0;
          if (e) { char* d; s_lo = (uint32_t)strtoul(e, &d, 16); if (*d == '-') s_hi = (uint32_t)strtoul(d + 1, 0, 16); } }
      if (s_hi && (uint32_t)ea < s_hi && (uint32_t)ea + size > s_lo) {
          static int _n = 0;
          if (PS3_LOG_FIRST(_n, 64))
              fprintf(stderr, "[dma-range] pc=0x%05X cmd=0x%X lsa=0x%05X ea=0x%08X size=%u\n",
                      (uint32_t)spu->pc & SPU_LS_MASK, cmd, lsa, (uint32_t)ea, size);
          /* ...and every 5 s, the bytes PUT into / GOT from the range. */
          { static volatile long long s_put, s_get; static unsigned long long s_t0;
            extern unsigned long long ps3_ms_now(void);
            if ((cmd & 0xF0) == 0x20) s_put += size; else if ((cmd & 0xF0) == 0x40) s_get += size;
            unsigned long long now = ps3_ms_now();
            if (!s_t0) s_t0 = now;
            if (now - s_t0 >= 5000) {
                fprintf(stderr, "[dma-range] %.0f B/s put, %.0f B/s get\n",
                        s_put * 1000.0 / (now - s_t0), s_get * 1000.0 / (now - s_t0));
                s_put = s_get = 0; s_t0 = now; } } } }
    /* Malformed transfers are REJECTED, as the hardware MFC does. The rules
     * are the ones the SDK's own dma.h asserts: a non-zero size, at most
     * 16 KB, a multiple of 16 once >= 16 bytes, and LSA/EA sharing 16-byte
     * alignment. Real hardware raises an MFC alignment exception and does
     * NOT move the data; performing it anyway lets one bad descriptor spray
     * the guest image. YDKJ issues exactly one such PUT -- 16 KB from a
     * 4-byte-aligned EA of 0x00542004, straight over the title's own data --
     * and every later call through the clobbered OPDs reports
     * "code 0x00000000 not registered".
     *
     * SPU_DMA_LAX=1 restores the old permissive behaviour. */
    { static int s_lax = -1; if (s_lax < 0) s_lax = getenv("SPU_DMA_LAX") ? 1 : 0;
      if (!s_lax) {
          /* A PUT into the null page is the same class of accident: lv2 reserves
           * the low 64 KB and no title DMAs there on purpose, so an EA that
           * small means the descriptor field holding the real destination came
           * through as zero. GT5P's second audio job spills its whole local
           * store (0x0000/0x4000/0x8000, 34 KB) to EA 0 on every pass --
           * 363,577 of 364,600 PUTs in a 40 s boot. Performing them writes
           * nothing useful and buries the real destinations in the histogram.
           * GETs from low EAs stay allowed: they only read garbage, and
           * LBP_SKIP_NULL_DMA already exists to test zeroing them instead. */
          int malformed = (size == 0) || (size > 0x4000)
                       || (size >= 16 && (size & 15))
                       || (((lsa ^ (uint32_t)ea) & 15) != 0)
                       || (mfc_is_put(cmd) && (uint32_t)ea < 0x10000u);
          if (malformed) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 8))
                  fprintf(stderr, "[mfc] REJECTED malformed transfer: img=%d pc=0x%05X"
                                  " cmd=0x%X lsa=0x%05X ea=0x%08X size=%u\n",
                          spu->image_id, (uint32_t)spu->pc & SPU_LS_MASK, cmd,
                          lsa, (uint32_t)ea, size);
              return 0;
          } } }
    /* SPU_DMACHK=1: report transfers that break the MFC rules the guest's own
     * dma.h asserts on -- size 0 or > 16 KB, size not a multiple of 16 for
     * transfers of 16+ bytes, or LSA/EA not sharing 16-byte alignment. */
    { static int s_dc = -1; if (s_dc < 0) s_dc = getenv("SPU_DMACHK") ? 1 : 0;
      if (s_dc) { static int _n = 0;
          int bad = (size == 0) || (size > 0x4000)
                 || (size >= 16 && (size & 15))
                 || (((lsa ^ (uint32_t)ea) & 15) != 0);
          if (bad && PS3_LOG_FIRST(_n, 12))
              fprintf(stderr, "[dmachk] BAD pc=0x%05X cmd=0x%X lsa=0x%05X ea=0x%08X size=%u%c",
                      (uint32_t)spu->pc & SPU_LS_MASK, cmd, lsa, (uint32_t)ea, size, 10); } }
    /* SPU_PUTHIST=1: histogram of PUT destinations by 1 MB bucket. "the SPU
     * ran 112k instructions" does not say whether its results reached the
     * buffer the RSX reads; this says where they actually went. */
    /* SPU_GETHIST=1: the same accounting for GETs, on the SOURCE side. A solver
     * whose inputs read back as zeros produces zeros no matter how many
     * instructions it runs. */
    { static int s_gh = -1; if (s_gh < 0) s_gh = getenv("SPU_GETHIST") ? 1 : 0;
      if (s_gh && mfc_is_get(cmd) && vm_base) {
          static uint32_t seen[48]; static int ns = 0;
          uint32_t k = (uint32_t)ea & ~0xFFFFu;
          int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == k) f = 1;
          if (!f && ns < 48) { seen[ns++] = k;
              uint32_t nzs = 0; const uint8_t* q = vm_base + (uint32_t)ea;
              for (uint32_t i7 = 0; i7 < size && i7 < 0x4000u; i7 += 7) if (q[i7]) nzs++;
              fprintf(stderr, "[getea] spu=0x%X 0x%08X size=%u srcNonZero=%u%c",
                      spu->spu_id, (uint32_t)ea, size, nzs, 10); } } }
    { static int s_ph = -1; if (s_ph < 0) s_ph = getenv("SPU_PUTHIST") ? 1 : 0;
      if (s_ph) { static unsigned long long ngets, nputs, nother;
          if (mfc_is_get(cmd)) ngets++; else if (mfc_is_put(cmd)) nputs++; else nother++;
          if (((ngets + nputs + nother) % 5000) == 0)
              fprintf(stderr, "[dma] gets=%llu puts=%llu other=%llu%c",
                      ngets, nputs, nother, 10); }
      if (s_ph && mfc_is_put(cmd)) {
          static unsigned long long buckets[4096]; static unsigned long long tot;
          buckets[((uint32_t)ea >> 20) & 4095]++;
          ++tot;
          /* On the first PUT to EA 0, dump the whole local store: the code that
           * computed the null destination, and the LS words it read it from,
           * are both in there. */
          if (tot == 1 && (uint32_t)ea == 0) {
              FILE* f = fopen("spu_ls_nullput.bin", "wb");
              if (f) { fwrite(spu->ls, 1, 0x40000, f); fclose(f);
                  fprintf(stderr, "[put] wrote spu_ls_nullput.bin (pc=0x%05X)%c",
                          (uint32_t)spu->pc & SPU_LS_MASK, 10); }
          }
          { static u32 seen[48]; static int ns = 0;
            u32 k = (uint32_t)ea & ~0xFFFFu;       /* 64 KB granularity */
            int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == k) f = 1;
            if (!f && ns < 48) { seen[ns++] = k;
                { u32 nzs = 0; const uint8_t* sp2 = &spu->ls[lsa & SPU_LS_MASK];
                  for (uint32_t i6 = 0; i6 < size && i6 < 0x4000u; i6 += 7)
                      if (sp2[i6]) nzs++;
                  fprintf(stderr, "[putea] spu=0x%X 0x%08X size=%u srcNonZero=%u%c",
                          spu->spu_id, (uint32_t)ea, size, nzs, 10); } } }
          if (tot <= 8)
              fprintf(stderr, "[put#%llu] img=%d pc=0x%05X ea=0x%08X lsa=0x%05X size=%u cmd=0x%X%c",
                      tot, spu->image_id, (uint32_t)spu->pc & SPU_LS_MASK,
                      (uint32_t)ea, lsa, size, cmd, 10);
          if ((tot % 200) == 0) {
              fprintf(stderr, "[puthist] after %llu puts:%c", tot, 10);
              for (int i = 0; i < 4096; i++) if (buckets[i])
                  fprintf(stderr, "   ea 0x%03X00000..  %llu puts%c",
                          i, buckets[i], 10);
          }
      } }
    /* SPU_MFC_TRACE: attribute silent DMA-poll loops (a wedged task whose
     * host thread samples "in ntdll" because VirtualQuery dominates). Prints
     * every 64k-th transfer per thread: enough to see the loop's pc/ea. */
    { static int s_t = -1; if (s_t < 0) { const char* e = getenv("SPU_MFC_TRACE");
        s_t = e ? atoi(e) : 0; if (e && !s_t) s_t = 1; }
      if (s_t) { static _Thread_local unsigned long long _n; ++_n;
        /* level 2+: also print each thread's first 192 transfers (setup DMAs
         * -- shows WHERE round configs/headers are fetched from). */
        if ((s_t >= 2 && _n <= 192) || (_n & 0xFFFFu) == 0)
            fprintf(stderr, "[mfc-trace] img=%d pc=0x%05X cmd=0x%X lsa=0x%05X "
                    "ea=0x%08X size=%u (#%llu this thread)\n",
                    spu->image_id, (uint32_t)spu->pc & SPU_LS_MASK, cmd, lsa,
                    (uint32_t)ea, size, _n);
        /* Forensic one-shot: on the FIRST GET from EA 0 (the FMOD node-walk
         * wedge), dump the previously staged node still in LS at this lsa
         * (its link field produced the null) and the same node's bytes in
         * guest RAM, so "stale LS staging" vs "PPU wrote a null link" is
         * decidable from one run. last-good EA tracked per (thread, GET). */
        { static _Thread_local uint32_t last_node_ea; static _Thread_local int dumped;
          if ((cmd & 0x40) && (uint32_t)ea == 0 && size >= 160 && !dumped) {
              dumped = 1;
              extern uint8_t* vm_base;
              fprintf(stderr, "[mfc-null] img=%d pc=0x%05X first null-EA GET "
                      "(lsa=0x%05X size=%u); last node GET ea=0x%08X -- dumping "
                      "staged node LS[0x25200] vs guest RAM copy\n",
                      spu->image_id, (uint32_t)spu->pc & SPU_LS_MASK, lsa, size,
                      last_node_ea);
              for (int r = 0; r < 336; r += 16) {
                  fprintf(stderr, "[mfc-null]  LS[0x25200+%03X]:", r);
                  for (int k = 0; k < 16; k += 4)
                      fprintf(stderr, " %02X%02X%02X%02X", spu->ls[(0x25200+r+k)&SPU_LS_MASK],
                              spu->ls[(0x25200+r+k+1)&SPU_LS_MASK], spu->ls[(0x25200+r+k+2)&SPU_LS_MASK],
                              spu->ls[(0x25200+r+k+3)&SPU_LS_MASK]);
                  if (vm_base && last_node_ea) {
                      fprintf(stderr, "  | RAM[0x%08X+%03X]:", last_node_ea, r);
                      for (int k = 0; k < 16; k += 4)
                          fprintf(stderr, " %02X%02X%02X%02X", vm_base[last_node_ea+r+k],
                                  vm_base[last_node_ea+r+k+1], vm_base[last_node_ea+r+k+2],
                                  vm_base[last_node_ea+r+k+3]);
                  }
                  fprintf(stderr, "\n");
              }
              fflush(stderr);
          }
          if ((cmd & 0x40) && (uint32_t)ea != 0 && lsa == 0x25200 && size == 336)
              last_node_ea = (uint32_t)ea;
        } } }
    /* cellAudio port-ring window: log every guest write into it (rare, load-
     * bearing -- the audio OUTPUT path). Same env gate as the sampler. */
    { static int s_pr = -1; if (s_pr < 0) s_pr = getenv("SPU_MFC_TRACE") ? 1 : 0;
      if (s_pr && (cmd & 0x20) && !(cmd & 0x40) &&
          (((uint32_t)ea >= 0x01000000u && (uint32_t)ea < 0x01800000u) ||
           ((uint32_t)ea >= 0x00927D00u && (uint32_t)ea < 0x00928000u))) {
          static int _n = 0;
          if (PS3_LOG_FIRST(_n, 48))
              fprintf(stderr, "[ring-PUT] img=%d pc=0x%05X ea=0x%08X size=%u lsa=0x%05X\n",
                      spu->image_id, (uint32_t)spu->pc & SPU_LS_MASK,
                      (uint32_t)ea, size, lsa);
      } }
    /* Validate size */
    if (size == 0 || size > MFC_MAX_DMA_SIZE)
        return -1;

    /* Mask LSA to local store range */
    lsa &= SPU_LS_MASK;

    /* Reject transfers that would overrun the 256 KB local store buffer (a real
     * SPU MFC requires the LS range to be valid; an out-of-range lsa+size here
     * would corrupt host heap past spu->ls). */
    if ((uint64_t)lsa + (uint64_t)size > (uint64_t)SPU_LS_SIZE)
        return -1;

    /* SPU thread local stores are mapped into the effective-address space at
     * 0xF0000000 + spu_num * 0x100000 (lv2 SYS_SPU_THREAD_BASE_LOW and
     * SYS_SPU_THREAD_OFFSET); a transfer there moves data between local
     * stores. Resistance 3's collision job gathers 16-byte records out of SPU
     * 0's local store this way (GETs from 0xF0007400); reading guest memory
     * there instead handed it zeros, and no query ever hit the level.
     * TODO: only SPURS policy contexts are registered (spu_thread_ls_peer);
     * plain SPU thread groups and the problem-state area above 0x40000 are
     * not mapped. */
    if ((uint32_t)ea >= SPU_THREAD_EA_BASE &&
        (uint32_t)ea < SPU_THREAD_EA_BASE + SPU_THREAD_LS_MAX * SPU_THREAD_EA_STRIDE &&
        (mfc_is_get(cmd) || mfc_is_put(cmd))) {
        uint32_t off = ((uint32_t)ea - SPU_THREAD_EA_BASE) % SPU_THREAD_EA_STRIDE;
        spu_context* peer = spu_thread_ls_peer(spu, ((uint32_t)ea - SPU_THREAD_EA_BASE) / SPU_THREAD_EA_STRIDE);
        if (peer && off + size <= SPU_LS_SIZE) {
            if (mfc_is_get(cmd)) memmove(&spu->ls[lsa], &peer->ls[off], size);
            else                 memmove(&peer->ls[off], &spu->ls[lsa], size);
            return 0;
        }
    }

    /* Reject transfers whose main-memory range is not committed guest memory,
     * so a garbage EA (e.g. from an incomplete SPURS context) is a failed DMA
     * rather than a host segfault. */
    if (!mfc_ea_range_committed(ea, size)) {
        static int s_warned = 0;
        if (PS3_LOG_FIRST(s_warned, 32))
            fprintf(stderr, "[spu-dma] SKIP %s img=%d pc=0x%05X lsa=0x%05X ea=0x%08X "
                    "size=%u%s (EA not committed -- bad/garbage DMA target)\n",
                    mfc_is_get(cmd) ? "GET" : "PUT", spu->image_id,
                    (uint32_t)spu->pc & SPU_LS_MASK, lsa, (uint32_t)ea, size,
                    (size <= 8 && ((uint32_t)ea & (size - 1))) ? " MISALIGNED" : "");
        /* SPU_DMA_SKIP_DUMP=1: show the LS payload a skipped PUT was carrying.
         * A job that DMAs a small buffer to a garbage EA in a tight loop is
         * usually an SPU-side assert/print path, and the payload names the
         * actual complaint -- far more useful than the address it failed at. */
        { static int s_d = -1; if (s_d < 0) s_d = getenv("SPU_DMA_SKIP_DUMP") ? 1 : 0;
          if (s_d && s_warned <= 2) {
            const uint8_t* q = spu->ls + (lsa & SPU_LS_MASK);
            fprintf(stderr, "  LS[0x%05X] ascii: ", lsa);
            for (uint32_t i = 0; i < 128; i++)
                fputc((q[i] >= 32 && q[i] < 127) ? q[i] : 46, stderr);
            fputc(10, stderr); fflush(stderr); } }
        return -1;
    }

    uint8_t* ls_ptr = &spu->ls[lsa];
    uint8_t* ea_ptr = vm_base + (uint32_t)ea; /* PS3 uses 32-bit effective addresses for SPU DMA */

    /* SPU_STACKEA_WATCH=1: the LBP JobManagerWorker completion protocol hands the
     * SPU job a completion-word EA (param[4]) that lives on the PPU stack
     * (0xD00Cxxxx = VM_STACK_BASE region); the job must DMA a nonzero word there
     * on completion. This catches (a) any DMA whose EA targets the stack region
     * -- a completion-write attempt -- and (b) any GET payload carrying a
     * 0xD00Cxxxx dword -- the completion EA arriving in a loaded job buffer.
     * Answers whether the EA ever reaches / is ever written by the SPU. */
    { static int s_se = -1; if (s_se < 0) s_se = getenv("SPU_STACKEA_WATCH") ? 1 : 0;
      if (s_se) {
        uint32_t e32 = (uint32_t)ea;
        if ((e32 & 0xFF000000u) == 0xD0000000u ||   /* DMA targeting the PPU stack */
            (e32 & 0xFFFF0000u) == 0x470A0000u) {   /* ...or the completion-word POOL */
            static int _n = 0; if (PS3_LOG_FIRST(_n, 60)) {
                uint32_t v0 = mfc_is_put(cmd) && size>=4 ?
                    ((ls_ptr[0]<<24)|(ls_ptr[1]<<16)|(ls_ptr[2]<<8)|ls_ptr[3]) : 0;
                fprintf(stderr, "[stackea] %s ea=0x%08X lsa=0x%05X size=%u img=%d pc=0x%05X"
                        " ls_word0=0x%08X\n", mfc_is_get(cmd)?"GET":"PUT", e32, lsa, size,
                        spu->image_id, (uint32_t)spu->pc & SPU_LS_MASK, v0);
                fflush(stderr); } }
      } }

#ifdef SPU_DMA_LOG
    { extern int g_spu_dma_log; if (g_spu_dma_log-- > 0)
        fprintf(stderr, "[spu-dma] %s lsa=0x%05X ea=0x%08X size=%u\n",
                mfc_is_get(cmd) ? "GET" : "PUT", lsa, (uint32_t)ea, size); }
#endif
    { static int s_t = -1; static int s_img = -2;
      if (s_t < 0) s_t = getenv("SPU_DMATRACE_ALL") ? 1 : 0;
      if (s_img == -2) { const char* e = getenv("YDKJ_DMA_IMG"); s_img = e ? atoi(e) : -1; }
      /* YDKJ_DMA_IMG=N: trace ONLY image N, uncapped (the 300-cap otherwise fills
       * with the always-running PM's DMA and hides a late image entirely). */
      if (s_t) {
        /* pc = the issuing code's LS address (maps 1:1 to a lifted spu_func_
         * name) — names the loop a task is spinning in without a debugger. */
        if (s_img >= 0) {
            if (spu->image_id == s_img)
                fprintf(stderr, "[dmatrace] %s lsa=0x%05X ea=0x%08X size=%u img=%d pc=0x%05X\n",
                        mfc_is_get(cmd) ? "GET" : "PUT", lsa, (uint32_t)ea, size, spu->image_id,
                        (uint32_t)spu->pc);
        } else { static int _n = 0; if (PS3_LOG_FIRST(_n, 300))
            fprintf(stderr, "[dmatrace] %s lsa=0x%05X ea=0x%08X size=%u img=%d pc=0x%05X\n",
                    mfc_is_get(cmd) ? "GET" : "PUT", lsa, (uint32_t)ea, size, spu->image_id,
                    (uint32_t)spu->pc); }
      } }
    /* Detect the cri task actually DECODING: a GET of the real video payload
     * (large, from a non-context EA) as opposed to the 64-byte context handshake
     * DMAs. Set a flag the dispatcher polls to know the task got real work. */
    { extern int g_cri_video_dma;
      if (spu->image_id == 22 && mfc_is_get(cmd) && size > 0x100)
          g_cri_video_dma = 1; }
    /* SPU_DSP_IMAGE_EA -- recover an SPU image load whose source address the
     * title lost. You Don't Know Jack's FMOD mixer relocates a DSP plugin into
     * local store and calls it, but the descriptor it builds carries a NULL
     * source address, so the transfer reads guest memory at 0, the mixer calls
     * into zeros, its job ends, and the event flag the menu waits on is never
     * set. The plugin itself is present and known: _sys_spu_image_import parsed
     * it moments earlier, and its segments are contiguous in the source image
     * (segment 0 at 0x4D3900 + (0x2C00 - 0x80) lands exactly on segment 1's
     * 0x4D6480), so a transfer of the image's span belongs at segment 0's
     * address. Match on the size the import recorded and substitute it.
     *
     * This is opt-in: it repairs a pointer the guest should have supplied, so
     * it must not mask the real defect by default. */
    /* SPU_DUMP_GET=<hexEA>: dump the source bytes the first time an SPU fetches
     * from that address. Fixed BSS structures have the same address in a
     * reference run, so this is what a dump from real hardware diffs against. */
    if (mfc_is_get(cmd) && size && vm_base) {
        static uint32_t s_dg = 0xFFFFFFFFu;
        if (s_dg == 0xFFFFFFFFu) { const char* e = getenv("SPU_DUMP_GET");
                                   s_dg = e ? (uint32_t)strtoul(e, 0, 0) : 0; }
        if (s_dg && (uint32_t)ea == s_dg) {
            static int done = 0;
            if (!done) { done = 1;
                uint32_t n = size > 128 ? 128 : size;
                fprintf(stderr, "[get-dump] img%d GET 0x%08X size=%u pc=0x%05X\n",
                        spu->image_id, (uint32_t)ea, size, (uint32_t)spu->pc & SPU_LS_MASK);
                for (uint32_t o = 0; o < n; o += 16) {
                    fprintf(stderr, "  +0x%03X:", o);
                    for (uint32_t i = 0; i < 16; i += 4) {
                        const uint8_t* q = vm_base + (uint32_t)ea + o + i;
                        fprintf(stderr, " %02X%02X%02X%02X", q[0], q[1], q[2], q[3]);
                    }
                    fprintf(stderr, "\n");
                }
                fflush(stderr);
            }
        }
    }
    /* The DSP descriptor arrives as a 368-byte GET shortly before the section
     * load; remember where it came from so the substitution below can name it.
     * That guest address is what a write-watch needs to find its producer. */
    static uint32_t s_desc_ea = 0;
    if (mfc_is_get(cmd) && size == 368) s_desc_ea = (uint32_t)ea;
    if (mfc_is_get(cmd) && !(uint32_t)ea && size) {
        static int s_di = -1;
        if (s_di < 0) s_di = getenv("SPU_DSP_IMAGE_EA") ? 1 : 0;
        extern uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
        if (s_di && g_spu_image_src_ea) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 8))
                fprintf(stderr, "[dsp-image] img%d GET ea=0 size=%u dest=0x%05X -> 0x%08X "
                        "(last imported SPU image: ls_start=0x%X span=%u) descriptor@0x%08X\n",
                        spu->image_id, size, lsa, g_spu_image_src_ea,
                        g_spu_image_ls_start, g_spu_image_span, s_desc_ea);
            ea = g_spu_image_src_ea;
            ea_ptr = vm_base + (uint32_t)ea;   /* the copy reads ea_ptr, not ea */
        }
    }
    /* DIAGNOSTIC (LBP_SKIP_NULL_DMA): a GET from a null/near-null EA reads guest
     * memory at ~0 (the ELF header / low mem) = garbage. The FMOD SPU mixer's DSP
     * buffer pointers are 0 in our run; if the real task would SKIP a null DSP
     * input (output silence), zeroing the LS target instead of reading garbage
     * lets us test whether the task then PROGRESSES (reaches a PUT / signals the
     * event flag) vs still loops. If it progresses, the null buffers are tolerable
     * and our lift is DMAing where HW skips; if not, the buffers must be real. */
    if (mfc_is_get(cmd) && (uint32_t)ea < 0x10000u) {
        static int s_skip = -1; if (s_skip < 0) s_skip = getenv("LBP_SKIP_NULL_DMA") ? 1 : 0;
        if (s_skip) {
            static int _n = 0; if (PS3_LOG_FIRST(_n, 20))
                fprintf(stderr, "[nulldma] img%u GET ea=0x%08X size=%u -> ZEROED (skipped)\n",
                        spu->image_id, (uint32_t)ea, size);
            memset(ls_ptr, 0, size);
            return 0;
        }
    }
    if (mfc_is_get(cmd)) {
        /* LBP overlay-load diagnosis: a GET of the FMOD overlay descriptor
         * (32B from ~0x94Fxxx) then a large GET from a NULL source = the
         * overlay never loads. Dump the descriptor content to see where the
         * real source EA was dropped. */
        { static int s_ovl = -1; if (s_ovl < 0) s_ovl = getenv("SPU_OVL_DIAG") ? 1 : 0;
          if (s_ovl) {
              /* overlay-load map: image-6 GET of a code-sized chunk into the
               * high LS overlay region, with its (now-correct) plugin source.
               * plugin EA = source - 0x100 (ELF header offset). */
              if (spu->image_id == 6 && size > 256 &&
                  lsa >= 0x20000 && lsa < 0x3A000 && (uint32_t)ea >= 0x800000) {
                  static int _n=0; if(PS3_LOG_FIRST(_n, 40))
                      fprintf(stderr, "[ovl-load] plugin~0x%08X -> LS 0x%05X size=%u pc=0x%05X%s",
                              (uint32_t)ea - 0x100, lsa, size, (uint32_t)spu->pc, "\n");
              }
              if (size == 32 && (uint32_t)ea >= 0x94F000 && (uint32_t)ea < 0x950000) {
                  static int _n=0; if(PS3_LOG_FIRST(_n, 12)) {
                      const uint8_t* d = ea_ptr;
                      fprintf(stderr, "[ovl-desc] ea=0x%08X:", (uint32_t)ea);
                      for (int i=0;i<32;i+=4) fprintf(stderr," %02X%02X%02X%02X",d[i],d[i+1],d[i+2],d[i+3]);
                      fprintf(stderr, "%s", "\n"); }
              }
              if ((uint32_t)ea < 0x1000 && size > 256) {
                  static int _n=0; if(PS3_LOG_FIRST(_n, 12))
                      fprintf(stderr, "[ovl-NULL] GET lsa=0x%05X ea=0x%08X size=%u pc=0x%05X img=%d%s",
                              lsa, (uint32_t)ea, size, (uint32_t)spu->pc, spu->image_id, "\n");
              }
          } }
        /* GET: main memory -> local store */
        memcpy(ls_ptr, ea_ptr, size);
        /* SPU_STACKEA_WATCH (b): scan the just-loaded payload for a 0xD00Cxxxx
         * dword = the completion-word EA arriving in a job buffer. */
        { static int s_se = -1; if (s_se < 0) s_se = getenv("SPU_STACKEA_WATCH") ? 1 : 0;
          if (s_se && size >= 4) { static int _n = 0;
            for (uint32_t o = 0; o + 4 <= size && _n < 60; o += 4) {
                uint32_t w = (ls_ptr[o]<<24)|(ls_ptr[o+1]<<16)|(ls_ptr[o+2]<<8)|ls_ptr[o+3];
                if ((w & 0xFFFF0000u) == 0xD00C0000u ||
                    (w & 0xFFFF0000u) == 0x470A0000u) { _n++;   /* completion-pool EA in payload */
                    fprintf(stderr, "[stackea] GET-payload has EA 0x%08X at LS 0x%05X"
                            " (from ea=0x%08X size=%u img=%d)\n", w, lsa + o,
                            (uint32_t)ea, size, spu->image_id);
                    fflush(stderr); } } } }
        /* SPU_SMC_WATCH: a DMA GET that lands inside the image's own code
         * segment is a code overlay = self-modification. */
        { static int s = -2; static uint32_t lo, hi, img;
          if (s == -2) { const char* e = getenv("SPU_SMC_WATCH");
            s = e ? atoi(e) : -1; img = (uint32_t)s;
            const char* l = getenv("SPU_SMC_LO"); lo = l ? (uint32_t)strtoul(l,0,0) : 0xA00;
            const char* h = getenv("SPU_SMC_HI"); hi = h ? (uint32_t)strtoul(h,0,0) : 0x3700; }
          if (s >= 0 && (uint32_t)spu->image_id == img &&
              lsa < hi && lsa + size > lo) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 32))
                  fprintf(stderr, "[spu-SMC] img=%d DMA-GET into CODE @0x%05X size=%u ea=0x%08X pc=0x%05X\n",
                          spu->image_id, lsa, size, (uint32_t)ea, (uint32_t)spu->pc & SPU_LS_MASK);
          } }
        /* Swappable-overlay tracking: a GET from a registered overlay source
         * (by EA or by content signature) marks that overlay's lifted
         * functions resident for this context. */
        { extern void spu_overlay_note_get(spu_context*, uint32_t, const uint8_t*, uint32_t);
          spu_overlay_note_get(spu, (uint32_t)ea, (const uint8_t*)ls_ptr, size); }
        /* SPU_LS_WATCH: a DMA GET landing on a watched LS line is how the PPU
         * delivers commands into the SPU's queue (bypasses spu_ls_write128). */
        { int _n; unsigned* _w = spu_ls_watch_list(&_n);
          for (int _i = 0; _i < _n; _i++) {
              if (_w[_i] >= lsa && _w[_i] < lsa + size) {
                  const uint8_t* q = &spu->ls[_w[_i] & (SPU_LS_MASK & ~0xFu)];
                  fprintf(stderr, "[spu-watch DMA-GET 0x%05X <- ea=0x%08X sz=%u img=%d] "
                          "%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                          _w[_i], (uint32_t)ea, size, spu->image_id,
                          q[0],q[1],q[2],q[3], q[4],q[5],q[6],q[7],
                          q[8],q[9],q[10],q[11], q[12],q[13],q[14],q[15]);
                  fflush(stderr);
              }
          } }
    } else if (mfc_is_put(cmd)) {
        /* PUT: local store -> main memory.
         *
         * A plain PUT is a store by another processor as far as every SPU
         * holding a reservation on the lines it covers is concerned: on
         * hardware those reservations are lost and their SPUs take
         * SPU_EVENT_LR. Unannounced, a peer's pending PUTLLC compares its
         * snapshot against a line this copy has already replaced and commits
         * over it, and a peer parked on RdEventStat sleeps through the write.
         *
         * So a reserved line's copy and its notify run as ONE critical section
         * under the lock-line lock -- the same contract the PPU store path and
         * the PUTLLC commit keep, and the only way the copy cannot land inside
         * a peer's compare-and-commit window. Only the reserved lines need it:
         * in a multi-line span the others are copied first, without the lock,
         * exactly as an unreserved span is, and the locked pass then copies the
         * lines it skipped and notifies every reserved one. A line reserved
         * after its unlocked copy is notified there but NOT copied again: a
         * peer may already have reserved and committed it on top of our bytes,
         * and a second copy would write that commit back over. A wide PUT that
         * touches one queue line no longer holds every other SPU's atomics off
         * for the whole copy. Spans
         * that touch no reserved line keep the lock-free copy: bulk asset PUTs
         * are large and hot, and the scan is a bitmap bit per 128 bytes against
         * a global that stays zero until an SPU reserves its first line.
         *
         * The unreserved path re-checks afterwards because a line can be
         * reserved between the scan and the end of the copy. That peer's
         * snapshot may be torn, so it gets its event and loses its reservation
         * rather than committing against a line it never saw whole. */
        {
            extern int  spu_coh_is_reserved(uint32_t);
            extern void spu_coh_notify_write(uint32_t);
            extern void spu_coh_notify_write_except(uint32_t, const void*);
            extern void spu_lockline_lock(void);
            extern void spu_lockline_unlock(void);
            extern void spu_lockguard_check(spu_context*, uint32_t, const uint8_t*, uint32_t, const char*);
            spu_lockguard_check(spu, (uint32_t)ea, (const uint8_t*)ls_ptr, size, "PUT");
            uint32_t a0 = (uint32_t)ea & ~127u;
            uint32_t a1 = ((uint32_t)ea + size - 1u) & ~127u;
            int span_reserved = 0;
            for (uint32_t a = a0; ; a += 128u) {
                if (spu_coh_is_reserved(a)) { span_reserved = 1; break; }
                if (a == a1) break;
            }
            /* Lines the unlocked pass left for the locked one: a 16 KiB
             * transfer spans at most 129 lines. */
            uint64_t locked_lines[3] = {0, 0, 0};
            if (span_reserved && a0 != a1 && ((a1 - a0) >> 7) < 64u * 3u) {
                const uint32_t ea32 = (uint32_t)ea;
                uint32_t i = 0;
                for (uint32_t a = a0; ; a += 128u, i++) {
                    const uint32_t lo = a > ea32 ? a - ea32 : 0u;
                    const uint32_t hi = a + 128u - ea32 < size ? a + 128u - ea32 : size;
                    if (spu_coh_is_reserved(a)) locked_lines[i >> 6] |= 1ull << (i & 63u);
                    else memcpy(ea_ptr + lo, ls_ptr + lo, hi - lo);
                    if (a == a1) break;
                }
                spu_lockline_lock();
                i = 0;
                for (uint32_t a = a0; ; a += 128u, i++) {
                    const uint32_t lo = a > ea32 ? a - ea32 : 0u;
                    const uint32_t hi = a + 128u - ea32 < size ? a + 128u - ea32 : size;
                    if ((locked_lines[i >> 6] >> (i & 63u)) & 1u) {
                        memcpy(ea_ptr + lo, ls_ptr + lo, hi - lo);
                        spu_coh_notify_write_except(a, spu);
                    } else if (spu_coh_is_reserved(a)) {
                        spu_coh_notify_write_except(a, spu);   /* reserved after its copy */
                    }
                    if (a == a1) break;
                }
                spu_lockline_unlock();
            } else if (span_reserved) {
                spu_lockline_lock();
                memcpy(ea_ptr, ls_ptr, size);
                for (uint32_t a = a0; ; a += 128u) {
                    if (spu_coh_is_reserved(a)) spu_coh_notify_write_except(a, spu);
                    if (a == a1) break;
                }
                spu_lockline_unlock();
            } else {
                memcpy(ea_ptr, ls_ptr, size);
                for (uint32_t a = a0; ; a += 128u) {
                    if (spu_coh_is_reserved(a)) {
                        spu_lockline_lock();
                        spu_coh_notify_write_except(a, spu);
                        spu_lockline_unlock();
                    }
                    if (a == a1) break;
                }
            }
        }
        /* Tell whoever is listening where this PUT landed.
         *
         * A title whose SPUs build the RSX command stream never tells libgcm
         * where that stream is -- it hands the RSX a `put` offset and nothing
         * else -- so the DMA that writes it is the only evidence of which
         * buffer the RSX is actually bound to. The GCM layer installs this to
         * find the pushbuffer; NULL for every title that does not. */
        { extern void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
          if (g_spu_put_hook) g_spu_put_hook((uint32_t)ea, size); }
        /* Bink sync-area watch (armed by the PPU barrier probe): log SPU PUTs
         * that touch the per-SPU lane counters. */
        { extern uint32_t g_barrier_sync_watch;
          uint32_t b = g_barrier_sync_watch;
          if (b && (uint32_t)ea < b + 0xC0 && (uint32_t)ea + size > b + 0x40) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 64)) {
                  /* spuNum lives in the kernel context at LS 0x1C8 (BE u32). */
                  uint32_t sn = ((uint32_t)spu->ls[0x1C8]<<24)|((uint32_t)spu->ls[0x1C9]<<16)|
                                ((uint32_t)spu->ls[0x1CA]<<8)|spu->ls[0x1CB];
                  const uint8_t* lp = (const uint8_t*)ls_ptr;   /* the 16B being PUT */
                  fprintf(stderr, "[sync-PUT] spuNum=%u pc=0x%05X ea=0x%08X (sync+0x%X) row={%02X%02X %02X%02X %02X%02X %02X%02X %02X%02X %02X%02X %02X%02X %02X%02X}\n",
                          sn, (uint32_t)spu->pc, (uint32_t)ea, (uint32_t)ea - b,
                          lp[0],lp[1],lp[2],lp[3],lp[4],lp[5],lp[6],lp[7],
                          lp[8],lp[9],lp[10],lp[11],lp[12],lp[13],lp[14],lp[15]);
              }
          } }
        /* POISON-DMA detector: does an SPU PUT write the singleton object region
         * (0x40003000-0x40005000) or carry the 0xC708C708 poison? This host-side
         * memcpy bypasses vm_write32/AWATCH, so it's the prime suspect for the
         * garbage fn-ptr fields that cause the 0xC708C708 vcall crash.
         * PUTs outside the region are only scanned for the poison word with
         * SPU_POISON_DMA_WATCH=1 (see below). */
        { uint32_t e = (uint32_t)ea;
          int hitregion = (e < 0x40005000u && e + size > 0x40003000u);
          int haspoison = 0;
          static int s_poison_watch = -1;
          /* SPU_POISON_DMA_WATCH=1 (any value): scan every PUT payload for the
           * poison word and also log PUTs that carry it outside the region.
           * Unset, only PUTs into the region are scanned (their lines are
           * unchanged): the scan is a second pass over every byte of every PUT. */
          if (s_poison_watch < 0) s_poison_watch = getenv("SPU_POISON_DMA_WATCH") ? 1 : 0;
          if (hitregion || s_poison_watch)
          for (uint32_t o = 0; o + 4 <= size; o += 4) {
              uint32_t w; memcpy(&w, (const char*)ls_ptr + o, 4);
              if (w == 0x08C708C7u) { haspoison = 1; break; } /* 0xC708C708 BE in LS bytes */
          }
          if (hitregion || haspoison) {
              static int _n = 0;
              if (PS3_LOG_FIRST(_n, 12))
                  fprintf(stderr, "[POISON-DMA] img%u PUT ea=0x%08X size=0x%X lsa=0x%X hitregion=%d haspoison=%d\n",
                          spu->image_id, e, size, lsa, hitregion, haspoison);
          } }
    }

    return 0;
}

/*
 * Execute a DMA list command (scatter/gather).
 * The list resides in the SPU's local store at `lsa`.
 * Each list element describes a (size, EA) pair for a sub-transfer.
 */
/* Core list runner used by both the initial submit and the stall-ack resume.
 * Transfers elements starting at elem_lsa; on a stall-and-notify element
 * (bit 15 of the size halfword) it PARKS the remainder in the context, raises
 * SPU event 0x2 (MFC DMA list stall-and-notify) and returns -- the WWS
 * jobmanager's interrupt handler processes the arrived portion and writes
 * MFC_WrListStallAck to resume the rest (mfc_list_stall_ack below). */
static inline int mfc_run_list(spu_context* spu, uint32_t elem_lsa,
                               uint32_t num_left, uint32_t dest_lsa,
                               uint64_t ea_base, uint32_t base_cmd, uint32_t tag)
{
    for (uint32_t i = 0; i < num_left; i++) {
        uint32_t el = (elem_lsa + i * 8) & SPU_LS_MASK;
        uint32_t size_and_flags = spu_ls_read32(spu, el);
        uint32_t eal = spu_ls_read32(spu, el + 4);

        /* CBEA list element word0 = [S:1][reserved:16][size:15]: the stall-
         * and-notify bit is BIT 31 (the wwsjob sentinel element is exactly
         * 0x80000000 = S set, size 0 -- a pure notification). The old bit-15
         * check never saw it, so the event was never raised. */
        uint32_t xfer_size = size_and_flags & 0x7FFF; /* low 15 bits */
        int stall_notify = (size_and_flags >> 31) & 1;

        uint64_t ea = (ea_base & 0xFFFFFFFF00000000ull) | eal;

        if (xfer_size) {
            /* Each list element occupies whole LS quadwords, even for
             * 1/2/4/8-byte transfers. The EA supplies its byte offset within
             * the first quadword. Keep the rounded cursor for stall/resume. */
            uint32_t transfer_lsa = (dest_lsa & ~15u) | (eal & 15u);
            int rc = mfc_do_transfer(spu, transfer_lsa, ea, xfer_size, base_cmd);
            if (rc != 0) return rc;
            dest_lsa = (dest_lsa & ~15u) + ((xfer_size + 15u) & ~15u);
        }

        if (stall_notify) {
            uint32_t t = tag & 0x1F;
            spu->list_stall_elem_lsa[t]  = (el + 8) & SPU_LS_MASK;
            spu->list_stall_remaining[t] = num_left - i - 1;
            spu->list_stall_dest_lsa[t]  = dest_lsa;
            spu->list_stall_ea_base[t]   = ea_base;
            spu->list_stall_cmd[t]       = base_cmd;
            spu->list_stall_mask |= (1u << t);  /* this tag now has a parked list */
            spu->list_stall_stat |= (1u << t);  /* accumulate into the notify mask */
            /* Reservation invalidation can publish LR from another thread, and
             * WrEventAck clears bits from this one. SPU_EVENT_SET is an atomic
             * fetch-or (#492), so none of the three can read-modify-write a
             * freshly raised notification away -- which is what this needed the
             * lock-line lock for before. */
            SPU_EVENT_SET(spu, 0x2u);           /* SPU_EVENT_SN stall-and-notify */
            /* Real MFC runs a queued list asynchronously, so the notify lands
             * AFTER the arming code finishes. We run it inline here, so hold the
             * resulting interrupt off for a few drain ticks -- otherwise the WWS
             * handler sees g_WwsJob_loadJobState still kNone and (correctly)
             * declines the Load->Run advance, and clear-on-read ch25 eats the
             * only stall. See spu_drain.c: g_sn_defer / SPU_SN_DEFER. */
            { extern void* volatile g_sn_defer_ctx;
              extern volatile unsigned g_sn_defer;
              extern unsigned spu_sn_defer_ticks(void);
              unsigned d = spu_sn_defer_ticks();
              if (d) { g_sn_defer_ctx = (void*)spu; g_sn_defer = d; } }
            spu_ch_wake(spu);
            { static int _n = 0; if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[mfc-list] STALL img=%d tag=%u elem@0x%05X "
                        "left=%u dest=0x%05X (SN raised, parked mask=0x%X) "
                        "loadJobState@12A0=%02X%02X%02X%02X %02X%02X%02X%02X\n",
                        spu->image_id, t, el, num_left - i - 1, dest_lsa,
                        spu->list_stall_mask,
                        spu->ls[0x12A0], spu->ls[0x12A1],
                        spu->ls[0x12A2], spu->ls[0x12A3],
                        spu->ls[0x12A4], spu->ls[0x12A5],
                        spu->ls[0x12A6], spu->ls[0x12A7]); }
            return 0;
        }
    }
    return 0;
}

/* Resume a parked list after MFC_WrListStallAck names its tag group. May park
 * again at the next stall element; on full drain the tag group completes. */
static inline int mfc_list_stall_ack(struct mfc_engine* mfc, spu_context* spu,
                                     uint32_t tag)
{
    uint32_t t = tag & 0x1F;
    if (!(spu->list_stall_mask & (1u << t))) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[mfc-list] StallAck tag=%u but no parked list "
                    "(parked mask=0x%X)\n", t, spu->list_stall_mask);
        return 0;
    }
    spu->list_stall_mask &= ~(1u << t);          /* clears; re-set if it re-parks */
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 16))
        fprintf(stderr, "[mfc-list] RESUME img=%d tag=%u elem@0x%05X left=%u\n",
                spu->image_id, t, spu->list_stall_elem_lsa[t],
                spu->list_stall_remaining[t]); }
    /* What the stall handler left in the remaining elements, and where they are
     * about to land. If the handler was supposed to fill in the claimed job's
     * EA and did not, the elements read back empty and the transfer is a no-op
     * -- which looks identical to "the pipeline never ran" from the PPU side. */
    { /* First 16 dumps per header call site, shared safely by its workers.
       * Saturate instead of wrapping the counter back into logging. */
      static volatile LONG _n = 0;
      LONG _seen = InterlockedCompareExchange(&_n, 0, 0);
      int _emit = 0;
      while (_seen < 16) {
          LONG _previous = InterlockedCompareExchange(&_n, _seen + 1, _seen);
          if (_previous == _seen) { _emit = 1; break; }
          _seen = _previous;
      }
      if (_emit) {
        uint32_t _e = spu->list_stall_elem_lsa[t] & SPU_LS_MASK;
        fprintf(stderr, "[mfc-list] RESUME-ELEMS dest=0x%05X elems\n0x%05X:",
                spu->list_stall_dest_lsa[t], _e);
        for (uint32_t _o = 0; _o < 16 && (_e + _o) + 3 < SPU_LS_SIZE; _o += 4)
            fprintf(stderr, " %02X%02X%02X%02X", spu->ls[_e+_o], spu->ls[_e+_o+1],
                    spu->ls[_e+_o+2], spu->ls[_e+_o+3]);
        fprintf(stderr, "\n");
      }
    }
    int rc = mfc_run_list(spu, spu->list_stall_elem_lsa[t], spu->list_stall_remaining[t],
                          spu->list_stall_dest_lsa[t], spu->list_stall_ea_base[t],
                          spu->list_stall_cmd[t], t);
    if (!(spu->list_stall_mask & (1u << t)))      /* ran to the end: tag done */
        mfc->tag_completed |= (1u << t);
    return rc;
}

static inline int mfc_do_list_transfer(spu_context* spu, uint32_t list_lsa,
                                        uint64_t ea_base, uint32_t list_size,
                                        uint32_t cmd)
{
    /* list_size is in bytes; each element is 8 bytes */
    uint32_t num_elements = list_size / 8;
    uint32_t base_cmd = cmd & ~0x04u; /* strip the 'list' bit to get base GET/PUT */
    return mfc_run_list(spu, list_lsa & SPU_LS_MASK, num_elements,
                        spu->mfc_lsa & SPU_LS_MASK, ea_base, base_cmd,
                        spu->mfc_tag);
}

/* ---------------------------------------------------------------------------
 * Enqueue an MFC command (called when SPU writes to MFC_Cmd channel)
 * -----------------------------------------------------------------------*/
static inline int mfc_enqueue(mfc_engine* mfc, spu_context* spu)
{
    if (mfc->queue_count >= MFC_QUEUE_DEPTH)
        return -1; /* queue full */

    uint32_t lsa  = spu->mfc_lsa;
    uint64_t ea   = ((uint64_t)spu->mfc_eah << 32) | spu->mfc_eal;
    uint32_t size = spu->mfc_size;
    uint32_t tag  = spu->mfc_tag;
    uint32_t cmd  = spu->ls[0]; /* overridden below */

    /* The cmd was just written to the MFC_Cmd channel -- we receive it
     * as a parameter to the channel write handler.  For this inline API,
     * the caller should pass it.  We use a wrapper below. */
    (void)cmd;
    return 0;
}

/*
 * Submit and immediately execute an MFC command.
 * This is the main entry point called when the SPU writes to MFC_Cmd.
 */
/* SPU_DMA_REPEAT_LOG support (see mfc_submit). Per-thread episode clock and
 * counters; the per-image totals are per thread too, so no line is shared. */
static inline uint64_t spu_dma_repeat_now_us(void)
{
#ifdef _WIN32
    return (uint64_t)GetTickCount64() * 1000u;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}
static SPU_THREAD_LOCAL struct {
    uint64_t start_us, lines, episodes;
    uint32_t start_pc, size;
    struct { int image; uint64_t n, us; } tot[16];
} t_dma_repeat_log;
static inline void spu_dma_repeat_log_start(const spu_context* spu)
{
    t_dma_repeat_log.start_us = spu_dma_repeat_now_us();
    t_dma_repeat_log.start_pc = (uint32_t)spu->pc & SPU_LS_MASK;
    t_dma_repeat_log.size = spu->mfc_size;   /* the repeated transfer's, not the one that ends the episode */
}
static inline void spu_dma_repeat_log_end(const spu_context* spu, uint32_t ea, uint32_t lsa, uint32_t reps, int64_t limit)
{
    const uint64_t us = spu_dma_repeat_now_us() - t_dma_repeat_log.start_us;
    if (t_dma_repeat_log.lines < (uint64_t)limit) {
        t_dma_repeat_log.lines++;
        fprintf(stderr, "[dma-repeat] spu=%u img=%d pc=0x%05X ea=0x%08X lsa=0x%05X size=%u repeats=%u us=%llu\n",
                spu->spu_id & 7u, spu->image_id, t_dma_repeat_log.start_pc, ea, lsa, t_dma_repeat_log.size, reps,
                (unsigned long long)us);
    }
    for (int i = 0; i < 16; i++) {
        if (t_dma_repeat_log.tot[i].n && t_dma_repeat_log.tot[i].image != spu->image_id) continue;
        t_dma_repeat_log.tot[i].image = spu->image_id; t_dma_repeat_log.tot[i].n++; t_dma_repeat_log.tot[i].us += us;
        break;
    }
    if ((++t_dma_repeat_log.episodes % 4096u) == 0) {
        fprintf(stderr, "[dma-repeat] spu=%u %llu episodes:", spu->spu_id & 7u, (unsigned long long)t_dma_repeat_log.episodes);
        for (int i = 0; i < 16 && t_dma_repeat_log.tot[i].n; i++)
            fprintf(stderr, " img%d n=%llu us=%llu", t_dma_repeat_log.tot[i].image,
                    (unsigned long long)t_dma_repeat_log.tot[i].n, (unsigned long long)t_dma_repeat_log.tot[i].us);
        fputc(10, stderr);
    }
}

/* The identical-transfer watchdog's state (see mfc_submit). One thread-local
 * object: every Darwin TLV access is a call, and this runs on every MFC command. */
static SPU_THREAD_LOCAL struct { uint32_t last_ea, last_lsa, rep; unsigned long long since; } t_rep;
/* The SPU sleeps until something wakes it. That is not a stuck job, even if it
 * then makes the same transfer as last time: Starhawk's post-processing tasks read
 * one header per signal, and the watchdog halted them after 30 s of no work. */
static inline void spu_dma_repeat_reset(void) { t_rep.rep = 0; t_rep.since = 0; }

static inline int mfc_submit(mfc_engine* mfc, spu_context* spu, uint32_t cmd)
{
    /* SPU_CMDHIST=1: every MFC command that reaches the engine, by opcode and
     * SPU image. Catches list DMAs (putl/getl) that never reach
     * mfc_do_transfer's per-element path. */
    { static int s_ch = -1; if (s_ch < 0) s_ch = getenv("SPU_CMDHIST") ? 1 : 0;
      if (s_ch) { static unsigned long long h[256][8]; static unsigned long long n;
          h[cmd & 0xFF][spu->image_id & 7]++;
          if ((++n % 300) == 0) {
              fprintf(stderr, "[cmdhist] %llu cmds%c", n, 10);
              for (int c = 0; c < 256; c++) for (int im = 0; im < 8; im++)
                  if (h[c][im]) fprintf(stderr, "   cmd=0x%02X img=%d  %llu%c",
                                        c, im, h[c][im], 10);
          } } }
    uint32_t lsa  = spu->mfc_lsa;
    uint64_t ea   = ((uint64_t)spu->mfc_eah << 32) | spu->mfc_eal;
    uint32_t size = spu->mfc_size;
    uint32_t tag  = spu->mfc_tag & 0x1F;
    int rc = 0;

    /* SPU_WATCHEA=<hex guest addr>: report every DMA whose destination range
     * covers one word, with the SPU id, its pc and the value the word holds
     * after the transfer.
     *
     * Written for one question. func_000D2298 -- the R3000 event callback the
     * scheduler fires at 0x106050 -- spins on
     *
     *     while (*(s + 0x88) != *(s + 0x00)) yield();     s = *(TOC-0x7D4C)
     *                                                       = 0x002DEF80
     *
     * and a freeze pins it at produced=0xDD, consumed=0xDC: one short, forever.
     * Nothing in that module's code stores +0x88, so the consumer count is
     * written from outside -- an SPU DMA is the obvious candidate, and this
     * says outright whether that is true. Watch 0x002DF008. */
    { static int s_we = -2; static uint32_t s_wa;
      if (s_we == -2) { const char* e = getenv("SPU_WATCHEA");
                        s_we = e ? 1 : 0;
                        s_wa = e ? (uint32_t)strtoul(e, 0, 16) : 0u; }
      if (s_we && vm_base && (uint32_t)ea <= s_wa && s_wa < (uint32_t)ea + size) {
          static unsigned long wn;
          /* SPU_WATCHEA_EVERY=<n> (default 64): print every nth hit. 1
           * shows the last transfers before a freeze, which a stride skips --
           * but at ~1000 lines/second it also changes the timing enough to
           * stop the freeze happening at all, so it is not the default. */
          static unsigned long s_wev;
          if (!s_wev) { const char* e2 = getenv("SPU_WATCHEA_EVERY");
                        s_wev = e2 ? strtoul(e2, 0, 0) : 64ul;
                        if (!s_wev) s_wev = 64ul; }
          if (wn <= 12 || (wn % s_wev) == 0) {
              uint32_t v; memcpy(&v, vm_base + s_wa, 4);
              v = (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
              fprintf(stderr, "[watchea] n=%lu spu%u cmd=0x%02X ea=0x%08X"
                              " size=%u lsa=0x%05X pc=0x%05X -> [0x%08X]=0x%08X\n",
                      wn, spu->spu_id & 7u, cmd & 0xFFu, (uint32_t)ea, size,
                      lsa, (uint32_t)spu->pc & SPU_LS_MASK, s_wa, v);
          }
      } }

    /* SPU_WATCHLSA=<hex LS addr>: every DMA whose LOCAL STORE range covers one
     * word, with the value that word holds after the transfer.
     *
     * The mirror image of SPU_WATCHEA, and it exists for the last unknown in
     * the spu4 deadlock. GETLLAR is verified correct at the moment it runs
     * (SPU_LLARWATCH: lsa=0x10800, and the word that lands equals memory), and
     * resv_line has exactly one writer in the whole runtime -- that same
     * GETLLAR. Yet at a freeze the snapshot holds the fresh produced value and
     * the local-store mirror at 0x10800 holds the previous one. So something
     * writes that mirror back to a stale value AFTER the GETLLAR, and a DMA is
     * the only thing that can do it without going through spu_ls_write128.
     * Watch LS 0x10800. */
    { static int s_wl = -2; static uint32_t s_wlsa;
      if (s_wl == -2) { const char* e7 = getenv("SPU_WATCHLSA");
                        s_wl = e7 ? 1 : 0;
                        s_wlsa = e7 ? (uint32_t)strtoul(e7, 0, 16) : 0u; }
      if (s_wl && lsa <= s_wlsa && s_wlsa < lsa + size) {
          static unsigned long wl;
          if (++wl <= 12 || (wl % 256) == 0) {
              const uint8_t* q = spu->ls + (s_wlsa & SPU_LS_MASK);
              fprintf(stderr, "[watchlsa] n=%lu spu%u cmd=0x%02X ea=0x%08X"
                              " lsa=0x%05X size=%u pc=0x%05X ->"
                              " LS[0x%05X]=0x%02X%02X%02X%02X\n",
                      wl, spu->spu_id & 7u, cmd & 0xFFu, (uint32_t)ea, lsa,
                      size, (uint32_t)spu->pc & SPU_LS_MASK, s_wlsa,
                      q[0], q[1], q[2], q[3]);
          }
      } }

    /* SPU_ROWCOV=<hex EA>: DMA write coverage of the 2048-byte VRAM row starting
     * there, as a count per 64-byte block, plus the current bytes.
     *
     * This exists to check a claim before it is believed. The 24-bit display
     * region is coherent for ~104 pixels and patterned after, which reads like
     * a transfer that writes one third of each row -- but watching a single byte
     * at offset 512 (well inside the "missing" part) showed 218 DMA writes
     * covering it. Those cannot both be true as stated. Coverage per block over
     * a whole row says whether the row is fully written with wrong DATA, or
     * partly written, and those are completely different bugs. */
    { static int s_rc = -2; static uint32_t s_rcb;
      if (s_rc == -2) { const char* e8 = getenv("SPU_ROWCOV");
                        s_rc = e8 ? 1 : 0;
                        s_rcb = e8 ? (uint32_t)strtoul(e8, 0, 16) : 0u; }
      if (s_rc && vm_base && mfc_is_put(cmd) &&
          (uint32_t)ea < s_rcb + 2048u && (uint32_t)ea + size > s_rcb) {
          static unsigned long blk[32]; static unsigned long rn;
          const uint32_t lo = (uint32_t)ea > s_rcb ? (uint32_t)ea : s_rcb;
          const uint32_t hi = ((uint32_t)ea + size < s_rcb + 2048u)
                            ? (uint32_t)ea + size : s_rcb + 2048u;
          for (uint32_t b = (lo - s_rcb) >> 6; b <= (hi - 1u - s_rcb) >> 6; b++)
              if (b < 32u) blk[b]++;
          if ((++rn % 4096) == 0) {
              fprintf(stderr, "[rowcov] %lu puts touching row 0x%08X;"
                              " writes per 64B block:\n ", rn, s_rcb);
              for (int b = 0; b < 32; b++) fprintf(stderr, " %lu", blk[b]);
              fprintf(stderr, "\n bytes:");
              for (int b = 0; b < 32; b++) {
                  const uint8_t* q = vm_base + s_rcb + (uint32_t)b * 64u;
                  fprintf(stderr, " %02X%02X", q[0], q[1]);
              }
              fprintf(stderr, "\n"); fflush(stderr);
          }
      } }

    /* SPU_VRAMPC=1: which SPU CODE writes PS1 VRAM, bucketed by the symbol it
     * falls in.
     *
     * Both SPU modules in ps1_netemu ship a .symtab (read in situ from the
     * firmware -- the extracted copies are truncated at the symtab), so the
     * rasteriser s functions have real names and known LS extents:
     *
     *   0x00188..0x0034F  BlockClear(GpuBlockClearCmd const*)
     *   0x00350..0x00757  Host2Local_Body(GpuH2LBodyCmd const*)
     *   0x00758..0x00927  Host2Local(GpuH2LCmd const*)
     *   0x00928..0x010F7  Local2Local(GpuL2LCmd const*)
     *   0x010F8..0x051E7  main
     *   0x051E8..0x086FF  DrawRect<0..3>(Code, int)
     *   0x08700..0x1493B  DrawEdge<0..3, 0..4>       -- the polygon rasteriser
     *
     * Every VRAM write traced so far came from 0x002E0 (BlockClear) or
     * 0x004DC/0x00598 (Host2Local_Body) and none from the DrawRect/DrawEdge
     * range, which would mean no geometry is rasterised at all -- the missing
     * 3D. That was noticed from three sampled addresses, so count them all. */
    { static int s_vp = -1;
      if (s_vp < 0) s_vp = getenv("SPU_VRAMPC") ? 1 : 0;
      if (s_vp && mfc_is_put(cmd) &&
          (uint32_t)ea >= 0x40600000u && (uint32_t)ea < 0x40700000u) {
          static unsigned long long b[8]; static unsigned long long n;
          static unsigned long long bytes[8];
          const uint32_t pc = (uint32_t)spu->pc & SPU_LS_MASK;
          int k = pc < 0x00188u ? 0
                : pc < 0x00350u ? 1     /* BlockClear */
                : pc < 0x00758u ? 2     /* Host2Local_Body */
                : pc < 0x00928u ? 3     /* Host2Local */
                : pc < 0x010F8u ? 4     /* Local2Local */
                : pc < 0x051E8u ? 5     /* main */
                : pc < 0x08700u ? 6     /* DrawRect */
                : pc < 0x1493Cu ? 7     /* DrawEdge */
                : 0;
          b[k]++; bytes[k] += size;
          /* And WHERE in the row the blit lands. PS1 VRAM rows are 2048 bytes;
           * in 24-bit mode a 320-pixel frame is 960 bytes, so buffer 0 is
           * bytes 0..959, buffer 1 is 960..1919, and anything past that is the
           * texture region. During the blank phase every VRAM write is a
           * Host2Local_Body blit -- the movie is still streaming -- yet the
           * screen shows nothing, so which of those three the frames land in is
           * the whole question. */
          { static unsigned long long zone[4];
            const uint32_t inrow = ((uint32_t)ea - 0x40600000u) % 2048u;
            const int z = inrow < 960u ? 0 : inrow < 1920u ? 1 : 2;
            zone[z] += size;
            if ((n % 20000) == 0)
                fprintf(stderr, "[vramzone] buf0(0..959)=%lluKB"
                                " buf1(960..1919)=%lluKB tex(1920+)=%lluKB\n",
                        zone[0] >> 10, zone[1] >> 10, zone[2] >> 10); }
          if ((++n % 20000) == 0) {
              static const char* nm[8] = { "other", "BlockClear",
                  "Host2Local_Body", "Host2Local", "Local2Local", "main",
                  "DrawRect", "DrawEdge" };
              fprintf(stderr, "[vrampc] %llu VRAM puts;", n);
              for (int q = 0; q < 8; q++)
                  if (b[q]) fprintf(stderr, " %s=%llu(%lluKB)",
                                    nm[q], b[q], bytes[q] >> 10);
              fprintf(stderr, "\n"); fflush(stderr);
          }
      } }

    /* SPU_H2LSRC=1: for each Host2Local_Body write to PS1 VRAM, the bytes it is
     * copying OUT of local store next to the bytes already at the destination.
     *
     * A PUT copies LS to memory verbatim -- there is no merge inside the DMA
     * engine. So "the writes write the old bytes back" can only mean the LS
     * buffer itself already holds those bytes when the PUT is issued. This
     * prints both sides at that instant, which decides between:
     *
     *   LS holds the pattern   -> the SPU never wrote real pixels into it, and
     *                            the question moves upstream of the blit
     *   LS holds real pixels   -> the destination comparison was wrong
     *
     * Host2Local_Body is LS 0x00350..0x00757 (from the firmware .symtab). */
    { static int s_hs = -1;
      if (s_hs < 0) s_hs = getenv("SPU_H2LSRC") ? 1 : 0;
      if (s_hs && vm_base && mfc_is_put(cmd) && size >= 16u &&
          (uint32_t)ea >= 0x40600000u && (uint32_t)ea < 0x40700000u) {
          const uint32_t pc = (uint32_t)spu->pc & SPU_LS_MASK;
          if (pc >= 0x00350u && pc < 0x00758u) {
              static unsigned long hn;
              if (++hn <= 10 || (hn % 200000) == 0) {
                  const uint8_t* src = spu->ls + (lsa & SPU_LS_MASK);
                  const uint8_t* dst = vm_base + (uint32_t)ea;
                  int same = 1;
                  for (uint32_t q = 0; q < 16u; q++)
                      if (src[q] != dst[q]) { same = 0; break; }
                  fprintf(stderr, "[h2lsrc] n=%lu pc=0x%05X ea=0x%08X size=%u"
                                  " LS=", hn, pc, (uint32_t)ea, size);
                  for (uint32_t q = 0; q < 12u; q++) fprintf(stderr, "%02X", src[q]);
                  fprintf(stderr, " VRAM=");
                  for (uint32_t q = 0; q < 12u; q++) fprintf(stderr, "%02X", dst[q]);
                  fprintf(stderr, " %s\n", same ? "IDENTICAL" : "differ");
              }
          }
      } }

    /* SPU_PUTEA=1: the first few FULL destination addresses per SPU. The 1 MB
     * bucket histogram showed spu1..3 writing only bucket 0 and spu0 buckets
     * 1..3, with nothing in bucket 4 -- where the composite samples PS1 VRAM
     * (RSX local + 0x400000). Buckets keep only 4 address bits, so that may be
     * an artifact of where RSX local memory actually sits; the full EA settles
     * it. */
    { static int s_pe = -1; if (s_pe < 0) s_pe = getenv("SPU_PUTEA") ? 1 : 0;
      if (s_pe && (cmd & 0xFF) >= 0x20u && (cmd & 0xFF) <= 0x2Fu) {
          static int shown[8];
          const unsigned sp2 = spu->spu_id & 7u;
          if (PS3_LOG_FIRST(shown[sp2], 6))
              fprintf(stderr, "[putea] spu%u cmd=0x%02X ea=0x%016llX size=%u lsa=0x%05X\n",
                      sp2, cmd & 0xFFu, (unsigned long long)ea, size, lsa);
      } }

    /* SPU_PUTHIST=1: where the SPUs actually WRITE, by 1 MB destination bucket
     * and transfer size.
     *
     * The PS1 GPU cores rasterise into VRAM by DMA, not by store, so this is
     * the only ground truth for what they produce. The PS1 framebuffer holds a
     * 24-pixel-period pattern from a six-entry palette while the texture half
     * of VRAM decodes to correct game art -- so the rasteriser runs and the
     * asset upload works, and the question is what geometry these transfers
     * actually have. */
    { static int s_ph = -1; if (s_ph < 0) s_ph = getenv("SPU_PUTHIST") ? 1 : 0;
      if (s_ph && (cmd & 0xFF) >= 0x20u && (cmd & 0xFF) <= 0x2Fu) {
          static unsigned long long n[8][16], byt[8][16], nsz[8][8], tot;
          const unsigned sp = spu->spu_id & 7u;
          const unsigned bucket = (unsigned)((ea >> 20) & 15u);
          unsigned sb = 0;
          { uint32_t z = size; while (z > 16u && sb < 7u) { z >>= 1; sb++; } }
          n[sp][bucket]++; byt[sp][bucket] += size; nsz[sp][sb]++;
          if ((++tot % 4096ull) == 0) {
              fprintf(stderr, "[puthist] %llu puts\n", tot);
              for (unsigned q = 0; q < 8; q++)
                  for (unsigned b = 0; b < 16; b++)
                      if (n[q][b])
                          fprintf(stderr, "   spu%u ea~0x%X00000  %llu puts  %llu bytes\n",
                                  q, b, n[q][b], byt[q][b]);
              for (unsigned q = 0; q < 8; q++) {
                  int any = 0;
                  for (unsigned b = 0; b < 8; b++) if (nsz[q][b]) any = 1;
                  if (!any) continue;
                  fprintf(stderr, "   spu%u sizes:", q);
                  for (unsigned b = 0; b < 8; b++)
                      if (nsz[q][b]) fprintf(stderr, " <=%u:%llu", 16u << b, nsz[q][b]);
                  fprintf(stderr, "\n");
              }
          }
      } }

    /* cri build (YDKJ_CRI_CHAIN): when the kernel DMA-loads the TASKSET policy
     * module (libsre guest 0x30023680) to LS 0xA00, switch this SPU's image to 23
     * so subsequent indirect branches to 0xA00 resolve lift_tsp (taskset policy)
     * instead of image-22's lift_pol (sys-service). The cri task (0x3000+) is
     * registered under both 22 and 23, so it still resolves after the switch. */
    if (lsa == 0xA00u && (uint32_t)ea == 0x30023680u) {
        static int s_cc = -1; if (s_cc < 0) s_cc = getenv("YDKJ_CRI_CHAIN") ? 1 : 0;
        if (s_cc) {
            spu->image_id = 23;
            fprintf(stderr, "[cri-chain] taskset policy DMA'd to LS 0xA00 -> SPU image -> 23\n");
            /* YDKJ_CRI_R4: the taskset policy entry (tsp func_00000A00) writes r4
             * into SpursTasksetContext.taskset @LS 0x27B8 (shufb gpr[4] -> +8), so
             * r4 MUST be the CellSpursTaskset EA (per RPCS3 cellSpursSpu.cpp). The
             * kernel->policy handoff doesn't convey it in our path, so the policy
             * DMAs the taskset from garbage -> reads waiting!=0 -> wrong resume
             * path -> savedContextLr=0. Inject r4 = taskset EA (0x0F000000) here.
             * u64 pref-doubleword: bytes0-3=0, bytes4-7=0x0F000000 -> _u32[0]=0,
             * _u32[1]=EA. Gated (default on with CRI_CHAIN unless YDKJ_NO_CRI_R4). */
            if (!getenv("YDKJ_NO_CRI_R4")) {
                /* Use libsre's REAL taskset when we have one. 0x0F000000 was a
                 * fabricated struct from when cellSpursCreateTask was a no-op;
                 * handing the policy that address makes it walk a taskset with
                 * no real task in it. */
                extern uint32_t g_ydkj_real_taskset_ea;
                uint32_t _ts = g_ydkj_real_taskset_ea ? g_ydkj_real_taskset_ea
                                                      : 0x0F000000u;
                spu->gpr[4]._u32[0] = 0x00000000u;
                spu->gpr[4]._u32[1] = _ts;
                fprintf(stderr, "[cri-chain] injected r4 = taskset EA 0x%08X (%s)\n",
                        _ts, g_ydkj_real_taskset_ea ? "real" : "synthetic");
            }
            fflush(stderr);
        }
    }

    /* A job re-issuing the SAME transfer forever is wedged, not slow: nothing
     * about its state can change if the DMA is all it is doing. This used to
     * count only REJECTED transfers, so once the EA check started committing
     * pages on demand the counter never advanced and a spinning job simply hung
     * the chain walker instead. Count repeats whether or not the transfer
     * succeeds, and halt at a known pc rather than hanging silently.
     * The count alone is not enough: polling a value another agent writes is
     * also the same transfer over and over. God of War: Ascension's EDGE
     * geometry jobs wait for ring space by re-reading an RSX label until the
     * GPU catches up, and 256 reads take well under a millisecond, so a
     * count-only rule halted a healthy job and wedged the frame. Halt only once
     * the repeats have also lasted SPU_DMA_REPEAT_SECS (default 30) of wall
     * time. Below that, back off 1 ms per repeat rather than spinning. */
    {
#define s_last_ea  t_rep.last_ea
#define s_last_lsa t_rep.last_lsa
#define s_rep      t_rep.rep
#define s_since    t_rep.since
      static uint32_t s_limit = 0; static unsigned long long s_secs, s_backoff_ms;
      extern unsigned long long ps3_ms_now(void);
      if (!s_limit) { const char* e = getenv("SPU_DMA_REPEAT_LIMIT");
                      s_limit = e ? (uint32_t)strtoul(e, 0, 0) : 256u;
                      e = getenv("SPU_DMA_REPEAT_SECS");
                      s_secs = e ? strtoull(e, 0, 0) : 30u;
                      e = getenv("SPU_DMA_REPEAT_BACKOFF_MS");
                      s_backoff_ms = e ? strtoull(e, 0, 0) : 2u; }
      /* SPU_DMA_REPEAT_LOG=<n>: report the first n repeat episodes per
       * thread as they end (image, pc, transfer, repeats, duration), and a
       * per-image total every 4096 episodes. Says what a job is polling and
       * how long it waits -- the watchdog's back-off is on the critical path
       * only when such episodes are. Unset: no cost beyond the existing test. */
      static int64_t s_log = -1;
      if (s_log < 0) { const char* e = getenv("SPU_DMA_REPEAT_LOG"); s_log = e ? atoll(e) : 0; }
      if ((uint32_t)ea == s_last_ea && lsa == s_last_lsa) {
          if (++s_rep >= s_limit) {
              unsigned long long now = ps3_ms_now();
              if (!s_since) {
                  s_since = now;
                  if (s_log) spu_dma_repeat_log_start(spu);
              }
              if (now - s_since >= s_secs * 1000u) {
                  s_rep = 0; s_since = 0;   /* re-arm: the chain may run this job again */
                  extern void spu_halt(spu_context*);
                  fprintf(stderr, "[spu-dma] img=%d pc=0x%05X: %u identical "
                          "transfers to ea=0x%08X -- halting the SPU\n",
                          spu->image_id, (uint32_t)spu->pc & SPU_LS_MASK, s_limit,
                          (uint32_t)ea);
                  fflush(stderr);
                  spu_halt(spu);
              }
              /* A job re-reading a word another agent writes (an RSX label, a
               * ring-space counter, a peer job's completion flag) is bound by
               * that write, and a 1 ms sleep per poll lands it up to a
               * millisecond late -- on the frame's critical path when the
               * poller is the frame's longest job. Yield for the first
               * SPU_DMA_REPEAT_BACKOFF_MS (default 2) of an episode, where a
               * healthy wait ends, and back off 1 ms per repeat after that. */
              else if (now - s_since < s_backoff_ms) SwitchToThread();
              else Sleep(1);
          }
      } else {
          if (s_log && s_rep >= s_limit) spu_dma_repeat_log_end(spu, s_last_ea, s_last_lsa, s_rep, s_log);
          s_last_ea = (uint32_t)ea; s_last_lsa = lsa; s_rep = 0; s_since = 0;
      }
#undef s_last_ea
#undef s_last_lsa
#undef s_rep
#undef s_since
    }

    /* Mark tag as in-progress */
    mfc->tag_completed &= ~(1u << tag);

    /* Handle sync/barrier commands */
    if (cmd == MFC_BARRIER_CMD || cmd == MFC_EIEIO_CMD || cmd == MFC_SYNC_CMD) {
        /* For synchronous emulation these are no-ops; all prior DMAs
         * have already completed. */
        mfc->tag_completed |= (1u << tag);
        return 0;
    }

    /* DMA trace for the cri task (image 22): log each transfer's LS/EA/size so we
     * can see the work-fetch GET (func_000040F0) that precedes the branch-to-0 and
     * whether its source EA holds valid work-queue data. Env SPU_DMATRACE_ALL. */
    {
        static int64_t dt=-2; if (dt==-2){ const char* e=getenv("SPU_DMATRACE_ALL"); dt=e?1:0; }
        /* SPU_DMATRACE=<img> traces one image; SPU_DMATRACE_ALL keeps the old
         * hardcoded pair. Seeing a job's FIRST transfers is how you tell a bad
         * parameter block from a bad address computed later. */
        /* SPU_DMATRACE takes an IMAGE ID, and that is a trap worth defusing:
         * "=1" reads like "on" and actually selects image 1, so tracing a
         * title whose work runs on image 4 prints NOTHING and reads as "this
         * SPU issues no DMA at all". That produced a confidently wrong writeup
         * for Guitar Hero III, whose task is in fact busy. Accept "all", and
         * announce once what was armed so silence is never ambiguous. */
        static int64_t only=-2;
        if (only==-2){ const char* e=getenv("SPU_DMATRACE");
            only = !e ? -1 : ((strcmp(e,"all")==0 || strcmp(e,"ALL")==0) ? -3
                                                                        : strtol(e,0,0));
            if (e) fprintf(stderr, "[DMA] SPU_DMATRACE armed for %s\n",
                           only==-3 ? "ALL images" : "one image id "
                                                     "(a bare number is an IMAGE ID, not on/off)");
        }
        if ((dt && (spu->image_id==22 || spu->image_id==23)) ||
            only==-3 || (only >= 0 && spu->image_id == only)) {
            static int _n=0; if (PS3_LOG_FIRST(_n, 160))
                fprintf(stderr, "[DMA] img%d cmd=0x%02X lsa=0x%05X ea=0x%09llX size=0x%X tag=%u\n",
                        spu->image_id, cmd, lsa, (unsigned long long)ea, size, tag);
            /* Show what a GET actually delivered. A job that reads its parameter
             * block and then computes a nonsense address is telling you the block
             * was empty, not that its arithmetic is wrong -- but only if you can
             * see the bytes. */
            if (_n <= 160 && mfc_is_get(cmd) && size <= 64 && vm_base &&
                mfc_ea_range_committed(ea, size)) {
                const uint8_t* s = vm_base + (uint32_t)ea;
                fprintf(stderr, "        got:");
                for (uint32_t k = 0; k < size; k++) fprintf(stderr, " %02X", s[k]);
                fputc(10, stderr);
            }
            /* YDKJ_CRI_R4 diag: when the policy issues the mis-computed context
             * DMA (img23, lsa=0x2780, garbage high EA), dump the loaded
             * SpursTasksetContext (LS 0x2700..0x27E0) so we can see which field
             * fed the bad EA. taskset@0x27B8, kernelMgmt@0x27C0, syscall@0x27C4. */
            if (spu->image_id==23 && lsa==0x2780u && ((ea>>32)&0xFFFF)) {
                static int _d=0; if (PS3_LOG_FIRST(_d, 3)) {
                    fprintf(stderr, "[cri-r4] BAD-DMA ea=0x%09llX; SpursTasksetContext LS[0x2700..0x27E0]:\n",
                            (unsigned long long)ea);
                    for (uint32_t o=0x2700; o<0x27E0; o+=16)
                        fprintf(stderr, "   LS[0x%04X]: %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n", o,
                            spu->ls[o+0],spu->ls[o+1],spu->ls[o+2],spu->ls[o+3], spu->ls[o+4],spu->ls[o+5],spu->ls[o+6],spu->ls[o+7],
                            spu->ls[o+8],spu->ls[o+9],spu->ls[o+10],spu->ls[o+11], spu->ls[o+12],spu->ls[o+13],spu->ls[o+14],spu->ls[o+15]);
                }
            }
            /* kernel bootstrap DMA: dump LS[0x1C0] (=r17, the packed instance EA via
             * the entry's cdd/cwd/shufb) to check if the EA got byte-mangled. */
            if (cmd==0x40 && lsa==0x3FFE0) {
                static int _k=0; if (PS3_LOG_FIRST(_k, 3)) {
                    const uint8_t* p=&spu->ls[0x1C0];
                    fprintf(stderr, "[DMA] LS[0x1C0] (r17, packed instance) = %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                        p[0],p[1],p[2],p[3],p[4],p[5],p[6],p[7],p[8],p[9],p[10],p[11],p[12],p[13],p[14],p[15]);
                    /* byte-order hypothesis: correct offset is 0xD00 (not 0xD0000).
                     * Dump guest mem at instance+0xD00 (the SPU-correct EA) vs +0xD0000. */
                    extern uint8_t* vm_base;
                    uint32_t inst = (uint32_t)(ea - 0xD0000u);  /* recover instance base */
                    for (uint32_t off2=0xD00; off2<=0xD0000; off2+= (0xD0000-0xD00)) {
                        const uint8_t* q = vm_base + inst + off2;
                        fprintf(stderr, "[DMA]   guest[inst+0x%05X = 0x%08X]: %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X\n",
                            off2, inst+off2, q[0],q[1],q[2],q[3],q[4],q[5],q[6],q[7],q[8],q[9],q[10],q[11],q[12],q[13],q[14],q[15]);
                    }
                }
            }
        }
    }

    /* Bink SPU (image 3) DMA trace: is the video decode dispatching real work?
     * Log only the INTERESTING transfers -- frame-sized (>256B) or targeting the
     * movie-plane main-heap region (0x40C00000..0x41000000) -- so if the log
     * stays empty the task only ever does <=128B control DMAs (stuck in the
     * SPURS job-queue kernel, never dispatching decode); if plane-sized PUTs
     * appear we learn where the decoded frame actually lands. Env SPU_DMATRACE_RAW. */
    {
        static int64_t bt=-2; if (bt==-2){ const char* e=getenv("SPU_DMATRACE_RAW"); bt=e?1:0; }
        if (bt && spu->image_id==3) {
            uint32_t ea32 = (uint32_t)ea;
            int is_put   = ((cmd & 0x20) && !(cmd & 0x40));   /* PUT-family */
            /* Uncapped histogram: total GET/PUT counts + bytes + the single
             * largest PUT (and its target) -- settles definitively whether the
             * task EVER outputs a frame-sized block, without per-entry caps. */
            static uint64_t n_get=0, n_put=0, b_get=0, b_put=0;
            static uint32_t max_put=0, max_put_ea=0, max_get=0;
            static uint64_t ticks=0;
            /* Track the unique DMA-issuing PCs (which code sites fire) + the
             * distinct GET-source / PUT-dest page set, so we see whether the
             * frame-output DMA site is ever reached and where data would land. */
            static uint32_t pcs[32]; static int npc=0;
            /* Dump the task-context/descriptor the kernel reads (GET from the
             * 0x49xxxxxx SPURS task region) -- reveals whether task 2 is marked
             * ready-with-work, scoping the dispatch fix. First 8 distinct EAs. */
            if (!is_put && (ea32 & 0xFF000000u) == 0x49000000u) {
                extern uint8_t* vm_base;
                static uint32_t seen[8]; static int ns=0; int f=0;
                for(int i=0;i<ns;i++) if(seen[i]==ea32){f=1;break;}
                if(!f && ns<8 && vm_base){ seen[ns++]=ea32;
                    const uint8_t* c = vm_base + ea32;
                    fprintf(stderr,"[bink-taskctx] GET ea=0x%08X size=0x%X:",ea32,size);
                    for(int i=0;i<0x40;i++){ if((i&15)==0) fprintf(stderr,"\n  +%02X:",i); fprintf(stderr," %02X",c[i]); }
                    fprintf(stderr,"\n"); }
            }
            { uint32_t p=(uint32_t)spu->pc & 0x3FFFF; int f=0;
              for(int i=0;i<npc;i++) if(pcs[i]==p){f=1;break;}
              if(!f && npc<32){ pcs[npc++]=p;
                fprintf(stderr,"[bink-dmapc] NEW dma site pc=0x%05X %s ea=0x%08X size=0x%X\n",
                    p, is_put?"PUT":"GET", ea32, size); } }
            /* Control-block command protocol dump: binkspu GETs the request at
             * 0x927E00 (what the PPU BinkDoFrame commands) and PUTs the response
             * at 0x927E80. Dump the first ~24 of each so we see the actual command
             * words + how binkspu answers -- pinpoints where the decode handshake
             * stalls (e.g. a "needs-decode"/frame-ready word the PPU never sets). */
            if (ea32 >= 0x00927E00u && ea32 < 0x00927F00u) {
                extern uint8_t* vm_base;
                static int nreq=0, nrsp=0;
                const uint8_t* c = is_put ? (spu->ls + (lsa & SPU_LS_MASK)) : (vm_base + ea32);
                int* cnt = is_put ? &nrsp : &nreq;
                /* Dump the first ~40 of each + then every 400th, so we see both the
                 * steady-state command binkspu keeps re-reading AND its response --
                 * to find the field the busy-loop polls that never changes. */
                if (*cnt < 40 || ((*cnt) % 400)==0) {
                    fprintf(stderr, "[bink-ctl] #%d %s ea=0x%08X pc=0x%05X:", *cnt, is_put?"RSP(put)":"REQ(get)",
                            ea32, (uint32_t)spu->pc & 0x3FFFF);
                    for (int i=0;i<0x20;i+=4)
                        fprintf(stderr, " %02X%02X%02X%02X", c[i],c[i+1],c[i+2],c[i+3]);
                    fprintf(stderr, "\n");
                }
                (*cnt)++;
            }
            if (is_put) { n_put++; b_put+=size; if (size>max_put){max_put=size;max_put_ea=ea32;} }
            else        { n_get++; b_get+=size; if (size>max_get) max_get=size; }
            /* Decode-progress tracker: the compressed-frame ring lives at 0x49Bxxxxx.
             * Record the lowest+highest frame-data EA read so we can see, over time,
             * whether binkspu advances forward through the stream (slow-but-decoding)
             * or freezes on the same window (truly stuck). */
            static uint32_t fd_lo=0xFFFFFFFFu, fd_hi=0;
            if (!is_put && (ea32 & 0xFFF00000u)==0x49B00000u) {
                if (ea32<fd_lo) fd_lo=ea32; if (ea32>fd_hi) fd_hi=ea32;
            }
            if ((++ticks % 2000)==0)
                fprintf(stderr, "[bink-dmahist] GET n=%llu bytes=%llu maxsz=0x%X | PUT n=%llu bytes=%llu maxsz=0x%X @0x%08X | sites=%d | framedata 0x%08X..0x%08X (span=0x%X)\n",
                        (unsigned long long)n_get,(unsigned long long)b_get,max_get,
                        (unsigned long long)n_put,(unsigned long long)b_put,max_put,max_put_ea,npc,
                        fd_lo,fd_hi, (fd_hi>=fd_lo)?(fd_hi-fd_lo):0);
        }
    }

    /* Policy-module observation trace: every SPURS PM run's first transfers,
     * always on (policy runs are rare and their DMA pattern is the primary
     * bring-up signal: joblist fetch, job-module loads, output stores). */
    if (spu->policy_mode) {
        static int _pn = 0;
        /* Cap the boot-time flood, but reopen the trace once the PPU is at the
         * job barrier (g_barrier_sync_watch armed): the post-ticket DMA
         * sequence is exactly what the pipeline diagnosis needs. */
        extern uint32_t g_barrier_sync_watch;
        static int _post = 0;
        /* Once the trace has closed (96 lines and the suppression notice)
         * nothing here can print again unless the barrier watch is armed, so
         * stop advancing the counter: every policy-module DMA on every SPU
         * thread was writing this one shared word. */
        if (_pn <= 96 || g_barrier_sync_watch) {
            int open = (_pn < 96) || (g_barrier_sync_watch && _post < 256);
            if (open) {
                if (_pn >= 96) _post++;
                fprintf(stderr, "[spurs-pm] DMA cmd=0x%02X lsa=0x%05X ea=0x%09llX size=0x%X tag=%u\n",
                        cmd, lsa, (unsigned long long)ea, size, tag);
            } else if (_pn == 96)
                fprintf(stderr, "[spurs-pm] DMA trace suppressed from here\n");
            _pn++;
        }
    }

    /* Execute the transfer.
     * List commands (GETL/PUTL...): per CBEA the LIST's local-store address is
     * carried in MFC_EAL (the PM writes EAL=list, LSA=dest) and each element
     * supplies the low-32 EA; only EAH carries through. Passing `lsa` as the
     * list address read list elements from the transfer DESTINATION. */
    if (mfc_is_list(cmd)) {
        /* List DMAs are rare, and they skip the per-element trace above, so
         * they are easy to miss entirely while diagnosing a pipeline that
         * never fills. Always report the issue: the DESTINATION lsa is the
         * value the whole transfer hangs on. */
        { static int _l = 0; if (PS3_LOG_FIRST(_l, 32))
            fprintf(stderr, "[mfc-list] ISSUE img=%d cmd=0x%02X dest_lsa=0x%05X "
                    "list\n0x%05X size=0x%X (%u elems) tag=%u\n",
                    spu->image_id, cmd, lsa, (uint32_t)ea & SPU_LS_MASK,
                    size, size / 8, tag); }
        rc = mfc_do_list_transfer(spu, (uint32_t)ea & SPU_LS_MASK,
                                  ea & 0xFFFFFFFF00000000ull, size, cmd);
    } else {
        rc = mfc_do_transfer(spu, lsa, ea, size, cmd);
    }

    /* wwsjob batch-fetch probe: the claim path GETs the batch's command data
     * to LS 0xC00; if this arrives empty/garbage the interrupt handler has
     * nothing to stage and the pipeline idles forever. Dump the first words. */
    if (spu->image_id == 2 && lsa == 0xC00 && cmd == 0x40 && rc == 0) {
        /* Global count of loadCommands fetches: the per-run claim-vs-stage
         * summary in spurs_policy.c diffs this across a PM run to catch the
         * dispatch that CLAIMS a ticket but never stages its job. */
        { extern SPU_THREAD_LOCAL volatile unsigned g_wws_batch_gets; g_wws_batch_gets++; }
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8)) {
            const uint8_t* p = spu->ls + 0xC00;
            fprintf(stderr, "[wws-batch] GET 0xC00 ea=0x%09llX size=0x%X:",
                    (unsigned long long)ea, size);
            for (uint32_t i = 0; i < size && i < 0x40; i += 4)
                fprintf(stderr, " %02X%02X%02X%02X", p[i], p[i+1], p[i+2], p[i+3]);
            fprintf(stderr, "\n"); fflush(stderr);
        }
        /* SPU_CMDDUMP=1: decode the FULL WWS command list (8-byte cmds). Each
         * CommandFlags u32: commandNum=(f>>9)&7, outputShareable=(f>>13)&1,
         * shareableWriteIfDiscarded=(f>>12)&1, logBufSet=(f>>5)&0xF, logBuf=f&0x1F.
         * Answers lifter-vs-builder: are shareable-output UseBuffer + kRunJob +
         * store commands PRESENT in the list the PPU built? */
        { static int s_cd = -1; if (s_cd < 0) s_cd = getenv("SPU_CMDDUMP") ? 1 : 0;
          if (s_cd) { static int _c = 0; if (PS3_LOG_FIRST(_c, 6)) {
            static const char* NM[8] = {"kNop","kReserveBufSet","kUseBuffer",
                "kUnreserveBufSets","kReqDepDec","kRunJob","kEndCommand","kInvalid"};
            const uint8_t* p = spu->ls + 0xC00;
            fprintf(stderr, "[cmddump] list ea=0x%09llX size=0x%X:\n", (unsigned long long)ea, size);
            for (uint32_t i = 0; i + 8 <= size && i < 0x400; i += 8) {
                uint32_t f = ((uint32_t)p[i]<<24)|((uint32_t)p[i+1]<<16)|((uint32_t)p[i+2]<<8)|p[i+3];
                uint32_t d = ((uint32_t)p[i+4]<<24)|((uint32_t)p[i+5]<<16)|((uint32_t)p[i+6]<<8)|p[i+7];
                unsigned cn = (f>>9)&7, sh = (f>>13)&1, sw = (f>>12)&1, lbs = (f>>5)&0xF, lb = f&0x1F;
                fprintf(stderr, "   +0x%03X f=%08X d=%08X  %-16s%s%s bufSet=%u buf=%u\n",
                        i, f, d, NM[cn], sh?" OUTSHARE":"", sw?" WRITEIFDISC":"", lbs, lb);
            }
            fflush(stderr);
          } } }
    }

    /* After a cri-task GET, dump the bytes it just read (the task context) so we
     * can tell if eaContext holds valid SPURS work data or garbage. */
    {
        static int64_t dt2=-2; if (dt2==-2){ const char* e=getenv("SPU_DMATRACE_ALL"); dt2=e?1:0; }
        if (dt2 && spu->image_id==22 && cmd==0x40 /*GET*/ && size<=0x80) {
            static int _g=0; if (PS3_LOG_FIRST(_g, 6)) {
                const uint8_t* p = spu->ls + (lsa & 0x3FFFF);
                fprintf(stderr, "[DMA] GET data @LS0x%05X (from ea=0x%09llX):", lsa, (unsigned long long)ea);
                for (uint32_t i=0;i<size && i<0x40;i+=4)
                    fprintf(stderr, " %02X%02X%02X%02X", p[i],p[i+1],p[i+2],p[i+3]);
                fprintf(stderr, "\n");
            }
        }
    }

    /* Mark tag as completed -- EXCEPT a list parked at a stall-and-notify
     * element: its tag group stays incomplete until MFC_WrListStallAck resumes
     * it to the end (mfc_list_stall_ack marks completion then). */
    if (!(spu->list_stall_mask & (1u << (tag & 0x1F))) &&
        ((cmd & 0xFFFFu) != MFC_SDCRZ_CMD || rc == 0))
        mfc->tag_completed |= (1u << tag);

    return rc;
}

/* ---------------------------------------------------------------------------
 * Tag group synchronization
 * -----------------------------------------------------------------------*/

/* Tag update types (values written to MFC_WrTagUpdate) */
#define MFC_TAG_UPDATE_IMMEDIATE  0  /* return status immediately */
#define MFC_TAG_UPDATE_ANY        1  /* wait for any tag in mask */
#define MFC_TAG_UPDATE_ALL        2  /* wait for all tags in mask */

/*
 * Query tag status.  Returns the bitmask of completed tags that match
 * the tag mask.  In synchronous mode, all submitted DMAs are already
 * complete, so this just returns the intersection.
 */
static inline uint32_t mfc_read_tag_status(const mfc_engine* mfc, uint32_t tag_mask)
{
    return mfc->tag_completed & tag_mask;
}

/*
 * Poll for tag completion.
 * update_type: 0 = immediate, 1 = any, 2 = all.
 * Returns the completed tag mask.  In synchronous mode, always succeeds.
 */
static inline uint32_t mfc_tag_wait(const mfc_engine* mfc, uint32_t tag_mask,
                                     uint32_t update_type)
{
    uint32_t completed = mfc->tag_completed & tag_mask;

    switch (update_type) {
    case MFC_TAG_UPDATE_IMMEDIATE:
        return completed;
    case MFC_TAG_UPDATE_ANY:
        /* In async mode we would block until any bit is set.
         * Synchronous: always returns immediately. */
        return completed;
    case MFC_TAG_UPDATE_ALL:
        /* Block until all bits in mask are set. */
        return completed;
    default:
        return completed;
    }
}

/* ---------------------------------------------------------------------------
 * Convenience: process an SPU channel write for MFC-related channels.
 * -----------------------------------------------------------------------*/
static inline void mfc_channel_write(mfc_engine* mfc, spu_context* spu,
                                      uint32_t channel, uint32_t value)
{
    switch (channel) {
    case MFC_LSA:
        spu->mfc_lsa = value;
        break;
    case MFC_EAH:
        spu->mfc_eah = value;
        break;
    case MFC_EAL:
        spu->mfc_eal = value;
        break;
    case MFC_Size:
        spu->mfc_size = value;
        break;
    case MFC_TagID:
        spu->mfc_tag = value & 0x1F;
        break;
    case MFC_Cmd:
        mfc_submit(mfc, spu, value);
        break;
    case MFC_WrTagMask:
        spu->mfc_tag_mask = value;
        break;
    case MFC_WrTagUpdate: {
        /* PS3RECOMP_TRACE: a wait for tags that are not complete yet -- one
         * an SPU would block in. Already-complete waits, the usual case with
         * this synchronous MFC, are not recorded. */
        uint64_t tr_t0 = ps3_trace_begin();
        if (tr_t0) {
            const uint32_t done = mfc->tag_completed & spu->mfc_tag_mask;
            if (value == MFC_TAG_UPDATE_IMMEDIATE || !spu->mfc_tag_mask ||
                (value == MFC_TAG_UPDATE_ALL ? done == spu->mfc_tag_mask : done != 0))
                tr_t0 = 0;
        }
        spu->mfc_tag_status = mfc_tag_wait(mfc, spu->mfc_tag_mask, value);
        ps3_trace_end(tr_t0, PS3_TR_SPU_TAG_WAIT, spu->mfc_tag_mask, spu->mfc_tag_status);
        /* WWS Run-promotion gate probe: after kCommandsExecuted the job manager
         * only calls ChangeLoadToRunJob if `ceq(RdTagStat, tagMask)` holds, i.e.
         * RdTagStat must equal the mask EXACTLY (mask 2 = tag 1 =
         * kLoadJob_readBuffers). Log the inputs so we can see whether the tag
         * really is reported complete. Env SPU_TAGPROBE=1. */
        { static int s_tp = -1;
          if (s_tp < 0) { const char* e = getenv("SPU_TAGPROBE"); s_tp = e ? 1 : 0; }
          if (s_tp && spu->image_id == 2) { static int _n = 0; if (PS3_LOG_FIRST(_n, 40))
              fprintf(stderr, "[tagprobe] img=%d upd=%u mask=0x%X completed=0x%X -> RdTagStat=0x%X%s\n",
                      spu->image_id, value, spu->mfc_tag_mask, mfc->tag_completed,
                      spu->mfc_tag_status,
                      (spu->mfc_tag_status == spu->mfc_tag_mask) ? "  (== mask: PROMOTE)" : "  (!= mask: idle)"); } }
        break;
    }
    case MFC_WrListStallAck:
        /* Acknowledge a stalled list element's tag group: resume the parked
         * list from the element after the stall point (may stall again). */
        mfc_list_stall_ack(mfc, spu, value);
        break;
    default:
        break;
    }
}

static inline uint32_t mfc_channel_read(mfc_engine* mfc, spu_context* spu,
                                         uint32_t channel)
{
    switch (channel) {
    case MFC_RdTagStat:
        return spu->mfc_tag_status;
    case MFC_RdTagMask:
        return spu->mfc_tag_mask;
    case MFC_RdListStallStat: {
        /* Accumulated tag-group mask of newly-stalled lists. Reading returns
         * the mask and clears it (RPCS3 ch_stall_stat semantics); the interrupt
         * handler's IhcLoop then drains every set bit, acking each via ch26. */
        uint32_t m = spu->list_stall_stat;
        spu->list_stall_stat = 0;
        /* A handler acknowledges Sn before it gets here, and that ack was held
         * back for the unread mask (SPU_WrEventAck). Left set, Sn interrupted
         * once more after the iret, for nothing. */
        if (spu->list_stall_sn_acked) {
            spu->list_stall_sn_acked = 0;
            SPU_EVENT_CLEAR(spu, 0x2u);
        }
        return m;
    }
    case MFC_RdAtomicStat:
        /* Result of the last atomic line op (GETLLAR/PUTLLC/PUTLLUC), set by
         * spu_mfc_atomic(): 0 = PUTLLC_SUCCESS, 1 = PUTLLC_FAILURE (line moved,
         * SPU must retry). Honoring this is what keeps the SPURS lock-free queue
         * consistent across concurrent SPU kernel threads. */
        return spu->atomic_stat;
    default:
        return 0;
    }
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SPU_DMA_H */
