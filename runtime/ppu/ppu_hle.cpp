/*
 * ps3recomp - PPU HLE bridge (NID -> host function dispatch)
 *
 * Connects the recompiled game's firmware imports to our HLE C libraries.
 * The game calls an imported function through its import stub; the lifter
 * emits `ps3_hle_call(<NID>, ctx)` for those addresses (see ppu_lifter.py
 * --imports). This resolves the NID to a registered HLE handler and marshals
 * the PPC calling convention into a native C call.
 *
 * PPC64 ELFv1 integer/pointer ABI: arguments in r3..r10 (gpr[3..10]), return
 * value in r3. The generic adapter casts the handler to a uint64-in/uint64-out
 * function and passes the 8 GPR argument slots; this covers the large majority
 * of cellXxx APIs (integer args/handles, s32 return). Functions that take or
 * return *pointers* need host<->guest address translation and so require a
 * per-function wrapper -- the generic path passes the raw value through.
 *
 * Compiled as C++ (matches the lifted output). Game-agnostic.
 */
#define PPU_NO_INLINE_LOADS   /* declares its own out-of-line vm_read* below */
#include <chrono>
#include "ppu_recomp.h"   /* ppu_context */
#include "ps3emu/nid.h"   /* ps3_nid_table, ps3_nid_entry */
#include "ps3emu/milestone.h" /* ps3_msf -- boot milestone log */
#include "ps3emu/ps3_ftrace.h"   /* PS3_FTRACE: spans of HLE import calls */
#include <stdlib.h>       /* getenv */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>       /* getenv, atoi (boot trace) */

/* Single flat NID -> handler table (all modules share it; resolution is by
 * NID which is globally unique). Sized for the firmware import surface. */
#define HLE_NID_CAP 4096
static ps3_nid_entry  g_hle_storage[HLE_NID_CAP];
static ps3_nid_table  g_hle_nids;
static int            g_hle_inited = 0;

extern "C" void ps3_hle_register(uint32_t nid, const char* name, void* handler)
{
    if (!g_hle_inited) { ps3_nid_table_init(&g_hle_nids, g_hle_storage, HLE_NID_CAP); g_hle_inited = 1; }
    ps3_nid_table_add(&g_hle_nids, nid, name, handler);
}

extern "C" uint32_t ps3_hle_count(void) { return g_hle_inited ? g_hle_nids.count : 0; }

/* Context-aware handlers: functions that need the full ppu_context (to read
 * args beyond the generic ABI, set registers like r13, touch memory, etc.).
 * Registered separately and dispatched before the generic table. */
typedef void (*hle_ctx_fn)(ppu_context*);
#define HLE_CTX_CAP 256
static struct { uint32_t nid; hle_ctx_fn fn; const char* name; } g_ctx[HLE_CTX_CAP];
static uint32_t g_ctx_count = 0;

/* NID -> handler, per calling thread. Both tables above are searched
 * linearly, g_ctx with about a hundred entries and g_hle_nids with over a
 * thousand, and a title calls a few imports tens of thousands of times a
 * second: God of War HD makes ~95k HLE calls a second in gameplay, most of
 * them cellGcmAddressToOffset and _sys_memcpy, and the two scans were most of
 * ps3_hle_call's cost. A slot keeps the indexes and the table sizes it was
 * filled against, so a registration made after the first call is still
 * found. Per thread, so no slot is read half-written. */
struct HleSlot { uint32_t nid, ctx_n, tab_n; int32_t ctx_i, tab_i; };
static thread_local HleSlot t_hle_slot[1024];
static const HleSlot* hle_slot(uint32_t nid)
{
    HleSlot* s = &t_hle_slot[(nid * 2654435761u) >> 22];
    const uint32_t ctx_n = g_ctx_count, tab_n = g_hle_inited ? g_hle_nids.count : 0;
    if (s->nid != nid || s->ctx_n != ctx_n || s->tab_n != tab_n || (!s->ctx_n && !s->tab_n)) {
        s->ctx_i = s->tab_i = -1;
        for (uint32_t i = 0; i < ctx_n; i++)
            if (g_ctx[i].nid == nid) { s->ctx_i = (int32_t)i; break; }
        if (s->ctx_i < 0 && tab_n) {
            const ps3_nid_entry* e = ps3_nid_table_find(&g_hle_nids, nid);
            if (e) s->tab_i = (int32_t)(e - g_hle_nids.entries);
        }
        s->nid = nid; s->ctx_n = ctx_n; s->tab_n = tab_n;
    }
    return s;
}

extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, hle_ctx_fn fn)
{
    if (g_ctx_count < HLE_CTX_CAP) {
        g_ctx[g_ctx_count].nid = nid; g_ctx[g_ctx_count].fn = fn;
        g_ctx[g_ctx_count].name = name ? name : "?";   /* named in the milestone log */
        g_ctx_count++;
    }
}

/* Leaf imports that can finish without the dispatcher: no guest code, no
 * change to r2, no blocking (ps3_hle_call still stores the caller's TOC slot,
 * as the full path's guard does). The module that implements one registers a
 * fast form beside the full handler. ps3_hle_call tries it first, and the fast form
 * returns 0 to take the full call instead (a contended lock that has to wait,
 * say). God of War HD takes an lwmutex about 640,000 times in one frame (its
 * allocator, when a wave spawns), and the dispatcher's guard and bookkeeping
 * were a large part of each. Registered at init, before guest threads run.
 * Fast calls do not show in PS3_FTRACE. */
typedef int (*hle_fast_fn)(ppu_context*);
#define HLE_FAST_N 64u
static struct { uint32_t nid; hle_fast_fn fn; } g_hle_fast[HLE_FAST_N];
extern "C" void ps3_hle_register_fast(uint32_t nid, hle_fast_fn fn)
{
    const uint32_t h = (nid * 2654435761u) >> 26;
    for (uint32_t i = 0; i < HLE_FAST_N; i++) {
        auto& e = g_hle_fast[(h + i) & (HLE_FAST_N - 1)];
        if (!e.fn || e.nid == nid) { e.nid = nid; e.fn = fn; return; }
    }
}
static inline hle_fast_fn hle_fast(uint32_t nid)
{
    const uint32_t h = (nid * 2654435761u) >> 26;
    for (uint32_t i = 0; i < HLE_FAST_N; i++) {
        const auto& e = g_hle_fast[(h + i) & (HLE_FAST_N - 1)];
        if (!e.fn) return nullptr;
        if (e.nid == nid) return e.fn;
    }
    return nullptr;
}

/* Is this NID implemented here? Lets a host boot harness that owns its own
 * import table decide, per import, whether to dispatch into these libraries or
 * fall back to its own stub -- without calling ps3_hle_call and getting an
 * "unresolved NID" error it cannot distinguish from a real failure. */
extern "C" int ps3_hle_has(uint32_t nid)
{
    for (uint32_t i = 0; i < g_ctx_count; i++)
        if (g_ctx[i].nid == nid) return 1;
    if (!g_hle_inited) return 0;
    ps3_nid_entry* e = ps3_nid_table_find(&g_hle_nids, nid);
    return (e && e->handler) ? 1 : 0;
}

/* Generic PPC integer/pointer ABI adapter. */
typedef uint64_t (*hle_generic)(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t, uint64_t, uint64_t, uint64_t);

/* Host VM store (defined in ppu_loader.cpp) — used for the TOC save below. */
void vm_write64(uint64_t addr, uint64_t val);

/* Breadcrumb for the crash reporter: the last firmware import dispatched, so a
 * host AV inside an HLE handler names the culprit NID/function. */
extern "C" uint32_t    g_last_hle_nid  = 0;
extern "C" const char* g_last_hle_name = "";

/* Which HLE each guest thread is currently INSIDE, indexed by ctx->thread_id.
 *
 * g_last_hle_name is a single global, so with several threads calling it names
 * whoever called most recently -- useless for "what is thread N wedged in".
 * A thread blocked in a host wait also leaves a stale CTR behind (Tokyo
 * Jungle's main thread reports CTR=sys_lwmutex_unlock long after that call
 * returned), so the CTR the watchdog prints is not the answer either. This is:
 * set on entry, cleared on every exit path by the guard below. */
#define PS3_HLE_INFLIGHT_MAX 64
extern "C" const char* g_hle_inflight[PS3_HLE_INFLIGHT_MAX] = { nullptr };

/* Real-PRX bridge: a loaded system PRX (libsre = cellSpurs/cellSync) may export
 * this NID. If so, dispatch into the REAL recompiled Sony code (its OPD -> our
 * indirect dispatcher -> the registered lifted libsre function) instead of the
 * HLE stub. prx_resolve_export returns 0 when no PRX exports the NID, so this is
 * a no-op when no PRX is loaded. */
extern "C" uint32_t prx_resolve_export(uint32_t nid);
extern "C" void     ps3_indirect_call(ppu_context* ctx);
extern "C" uint32_t vm_read32(uint64_t a);
extern "C" void     vm_write32(uint64_t a, uint32_t v);
extern "C" uint64_t ppu_guest_call(uint32_t opd,
                                    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);
/* Weak: builds that don't link cellGcmSys.c (test harnesses) get a null and skip. */
extern "C" __attribute__((weak)) void ppu_gcm_pump(void);
/* The SPURS SPU kernel spawn hook, whose real definition is per-port
 * (flow_spurs_kernel.c). This used to be a weak extern DECLARATION written at
 * block scope inside ps3_hle_call, guarded by a test of its own address -- so
 * it read exactly like an optional hook and was not one. A weak attribute on a
 * block-scope declaration does not make the symbol weak, and a weak reference
 * with no definition anywhere is an undefined symbol on Mach-O regardless. Any
 * build without that per-port file failed to link, which is every build except
 * one, and it went unnoticed because nothing else had ever linked this
 * scaffold. A weak DEFINITION is the shape that works, and it is the one
 * ppu_hle_register_all at the bottom of this file already uses: the port's
 * strong definition overrides it, and everyone else gets the no-op. */
extern "C" void flow_spurs_kernel_spawn_postinit(void) __attribute__((weak));
extern "C" void flow_spurs_kernel_spawn_postinit(void) {}
#include "../platform/win32_backtrace.h"   /* RtlCaptureStackBackTrace / GetModuleHandleA on POSIX */
#include "ps3emu/log_first.h"

/* An unresolved NID is a firmware import we never registered. Returning
 * CELL_OK "so the game keeps going" is the single biggest source of
 * days-long debugging in this project: the title reads back untouched
 * out-params and proceeds on fabricated state, then deadlocks or crashes
 * far from the actual gap. The unregistered mouse (a phantom device polled
 * forever) and six whole modules whose names never matched a source file
 * all reached the game this way.
 *
 * So: report every DISTINCT unresolved NID exactly once (not a global
 * first-40 cap that hides everything after the 40th unique import), count
 * how often each is hit, and make the fabricated return an explicit CHOICE
 * rather than the silent default.
 *
 * The default stays CELL_OK, because faking is currently LOAD-BEARING: LBP
 * calls cellFsSdataOpen (0xB1840B53, its encrypted data file) and cellHttpsInit
 * (0x522180BC) during early boot and shuts down cleanly if either fails, so
 * PS3_HLE_UNRESOLVED=fail dies at 144 log lines vs ~148,000. The days-long
 * debugging was never caused by the fake per se -- it was caused by the fake
 * being SILENT (a global first-40-line cap hid every import past the 40th). So
 * the fix is visibility: report each DISTINCT unresolved NID once, with a hit
 * count, always. `fail` remains available to A/B which missing import is
 * load-bearing -- run it and read the two or three NIDs it reports.
 *
 *   PS3_HLE_UNRESOLVED = ok   (default): r3 = CELL_OK, reported once per NID.
 *                        = fail: r3 = CELL_ERROR_ERROR, to find load-bearing
 *                                imports (expect an early, clean shutdown).
 */
static void ps3_hle_unresolved(uint32_t nid, ppu_context* ctx)
{
    enum { CELL_ERROR_ERROR = (int)0x8001003Fu };  /* generic CELL failure */
    static int s_fake = -1;
    if (s_fake < 0) {
        const char* m = getenv("PS3_HLE_UNRESOLVED");
        s_fake = (m && (m[0]=='f' || m[0]=='F')) ? 0 : 1;   /* "fail" -> error, else fake */
    }
    /* First-seen set: report each NID once, then count silently. Linear scan
     * over a small array -- the count of DISTINCT unresolved NIDs a title hits
     * is tens, not thousands (the log-flooders are all the SAME NID). */
    static uint32_t seen[512];
    static uint32_t hits[512];
    static uint32_t n_seen = 0;
    uint32_t i = 0;
    for (; i < n_seen; i++) if (seen[i] == nid) break;
    if (i == n_seen && n_seen < 512) { seen[n_seen] = nid; hits[n_seen] = 0; n_seen++; }
    uint32_t count = (i < 512) ? ++hits[i] : 0;
    (void)count;
    if (count == 1) {
        fprintf(stderr, "[hle] UNRESOLVED NID 0x%08X -> faking %s "
                        "(unregistered import%s)\n",
                nid, s_fake ? "CELL_OK" : "CELL_ERROR_ERROR",
                s_fake ? "; PS3_HLE_UNRESOLVED=fail to find load-bearing ones"
                       : "");
        /* The caller's signature, observed black-box: r3..r10 are arguments
         * 1..8, and the PPC64 ELFv1 parameter save area at SP+112 carries
         * arg9 onward -- the same ABI libs/network/sceNpScore.c documents for
         * its ctx handlers. First hit only: one dump per distinct NID, the
         * same visibility contract as the report above. This is what lets
         * whoever implements the missing handler write it from an observed
         * call rather than from anyone else's source. */
        const uint64_t* g = ctx->gpr;
        uint32_t sp = (uint32_t)g[1];
        fprintf(stderr,
                "[hle]   0x%08X tid=%-3u r3 =%016llX r4 =%016llX "
                "r5 =%016llX r6 =%016llX\n"
                "[hle]   0x%08X          r7 =%016llX r8 =%016llX "
                "r9 =%016llX r10=%016llX\n"
                "[hle]   0x%08X          sp =%016llX lr =%016llX\n",
                nid, (unsigned)ctx->thread_id,
                (unsigned long long)g[3], (unsigned long long)g[4],
                (unsigned long long)g[5], (unsigned long long)g[6],
                nid,
                (unsigned long long)g[7], (unsigned long long)g[8],
                (unsigned long long)g[9], (unsigned long long)g[10],
                nid, (unsigned long long)g[1], (unsigned long long)ctx->lr);
        if (sp) {   /* sp==0 means a synthetic context; skip the guest read */
            fprintf(stderr,
                    "[hle]   0x%08X          arg9=%016llX arg10=%016llX "
                    "arg11=%016llX arg12=%016llX  @SP+112 "
                    "(0 = unreadable)\n",
                    nid,
                    (unsigned long long)(((uint64_t)vm_read32((uint64_t)sp + 112) << 32) |
                                          vm_read32((uint64_t)sp + 116)),
                    (unsigned long long)(((uint64_t)vm_read32((uint64_t)sp + 120) << 32) |
                                          vm_read32((uint64_t)sp + 124)),
                    (unsigned long long)(((uint64_t)vm_read32((uint64_t)sp + 128) << 32) |
                                          vm_read32((uint64_t)sp + 132)),
                    (unsigned long long)(((uint64_t)vm_read32((uint64_t)sp + 136) << 32) |
                                          vm_read32((uint64_t)sp + 140)));
        }
    }

    ctx->gpr[3] = s_fake ? 0u : (uint64_t)(uint32_t)CELL_ERROR_ERROR;
}

extern "C" void ppu_prof_stamp(void* ctx, unsigned lr);

/* PS3_HLE_TOP=<seconds>: the most-called HLE imports over each window, with
 * the guest thread and caller of the last call. PS3_HLE_TRACE logs the first N
 * calls from boot, which says nothing about a stall ten minutes in; this says
 * what every thread is doing now (polling a pad, spinning on a lwcond, feeding
 * a decoder that never takes the data). Counts are unlocked: a lost increment
 * can't change which import is on top. */
static void hle_top_note(uint32_t nid, const char* name, const ppu_context* ctx, long window_s)
{
    enum { HT_MAX = 256 };
    static uint32_t ht_nid[HT_MAX]; static const char* ht_name[HT_MAX];
    static unsigned ht_n[HT_MAX], ht_tid[HT_MAX], ht_lr[HT_MAX];
    static int ht_used = 0;
    static unsigned long long ht_t0 = 0;
    int i = 0;
    for (; i < ht_used; i++) if (ht_nid[i] == nid) break;
    if (i == ht_used && ht_used < HT_MAX) { ht_nid[i] = nid; ht_name[i] = name; ht_used++; }
    if (i < HT_MAX) {
        ht_n[i]++;
        ht_tid[i] = (unsigned)ctx->thread_id;
        ht_lr[i] = (unsigned)ctx->lr;
    }
    unsigned long long now = (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();   /* not ps3_qpc_us: fixtures link this file without cellGcmSys */
    if (!ht_t0) { ht_t0 = now; return; }
    if (now - ht_t0 < (unsigned long long)window_s * 1000000ull) return;
    ht_t0 = now;
    fprintf(stderr, "--- HLE calls (last %lds) ---\n", window_s);
    for (int k = 0; k < 10; k++) {
        int best = -1;
        for (int j = 0; j < ht_used; j++)
            if (ht_n[j] && (best < 0 || ht_n[j] > ht_n[best])) best = j;
        if (best < 0) break;
        fprintf(stderr, "  %8u  %-36s tid=%-3u lr=0x%08X\n",
                ht_n[best], ht_name[best], ht_tid[best], ht_lr[best]);
        ht_n[best] = 0;
    }
    for (int j = 0; j < ht_used; j++) ht_n[j] = 0;
}
extern "C" uint32_t ppu_prof_resolve_host(void* ra);
/* ---- PS3_CALLTRACE: firmware call trace (JSONL) ----------------------------
 * See ppu_calltrace.h and docs/HLE_TRACE_DIFF.md. One line per call, written
 * when the call returns (so a nested call -- an HLE call that runs a guest
 * callback that makes another -- is written before the call around it; the
 * per-thread "seq" is taken at entry and gives the call order). */
#include "ppu_calltrace.h"
#include <mutex>
#include <vector>
extern "C" int ppu_prof_snapshot(int idx, unsigned* tid, unsigned* cia, const char** name);   /* sys_ppu_thread.c */
extern "C" uint32_t cellGcm_flip_request_count(void);   /* cellGcmSys.c: guest flips requested so far */
#include <atomic>
#include <string>
#include <stdarg.h>
#include <string.h>

extern "C" uint8_t* vm_base;   /* guest arena (the host defines it, in C) */
extern "C" int g_ps3_calltrace = -1;
namespace {
FILE*        s_ct_file = nullptr;
std::mutex   s_ct_mu;
uint32_t     s_ct_win = 256;
uint64_t     s_ct_max = 0;
std::atomic<uint64_t> s_ct_count{0};
uint64_t     s_ct_t0_us = 0;
uint64_t     s_ct_last_flush_us = 0;
struct CtRule { int exclude; int kind; uint32_t nid; int sc; std::string name; int prefix; };
std::vector<CtRule> s_ct_rules;
int          s_ct_has_include = 0;
/* Filter verdict per NID / syscall: 0 unknown, 1 trace, 2 skip. Read without
 * the lock; a lost store only repeats the rule walk. */
uint8_t      s_ct_sc_ok[1024];
uint32_t     s_ct_nid_key[4096];
uint8_t      s_ct_nid_ok[4096];
enum { CT_MAX_DEPTH = 16 };
struct CtThread { uint64_t seq = 0; int depth = 0; uint8_t* pool = nullptr; unsigned tid = ~0u; };
thread_local CtThread tl_ct;
std::atomic<uint32_t> s_ct_next_tid{1};

uint64_t ct_now_us()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* Name and handler lookups over the two registration tables above. */
int ct_ctx_find(uint32_t nid)
{
    for (uint32_t i = 0; i < g_ctx_count; i++)
        if (g_ctx[i].nid == nid) return (int)i;
    return -1;
}

ps3_nid_entry* ct_nid_find(uint32_t nid)
{
    return g_hle_inited ? ps3_nid_table_find(&g_hle_nids, nid) : nullptr;
}

const char* ct_hle_name(uint32_t nid)
{
    const int i = ct_ctx_find(nid);
    if (i >= 0) return g_ctx[i].name;
    ps3_nid_entry* e = ct_nid_find(nid);
    return (e && e->name) ? e->name : nullptr;
}

/* Which implementation serves the call: a loaded system PRX (the real
 * firmware code, lifted), one of our HLE handlers, or nothing. */
const char* ct_impl(uint32_t nid)
{
    if (prx_resolve_export(nid)) return "prx";
    if (ct_ctx_find(nid) >= 0) return "hle";
    ps3_nid_entry* e = ct_nid_find(nid);
    return (e && e->handler) ? "hle" : "unresolved";
}

int ct_rule_match(const CtRule& r, int kind, uint32_t id, const char* name)
{
    if (r.kind == PS3_CT_SYSCALL) return kind == PS3_CT_SYSCALL && (r.sc < 0 || (uint32_t)r.sc == id);
    if (kind != PS3_CT_HLE) return 0;
    if (r.nid) return r.nid == id;
    if (!name) return 0;
    return r.prefix ? strncmp(name, r.name.c_str(), r.name.size()) == 0 : r.name == name;
}

int ct_wanted(int kind, uint32_t id)
{
    if (s_ct_rules.empty()) return 1;
    uint8_t* slot = nullptr;
    if (kind == PS3_CT_SYSCALL) { if (id < 1024) slot = &s_ct_sc_ok[id]; }
    else {
        uint32_t h = (id * 2654435761u) >> 20;
        for (uint32_t k = 0; k < 4096; k++, h = (h + 1) & 4095) {
            if (s_ct_nid_key[h] == id && s_ct_nid_ok[h]) { slot = &s_ct_nid_ok[h]; break; }
            if (!s_ct_nid_ok[h]) { s_ct_nid_key[h] = id; slot = &s_ct_nid_ok[h]; break; }
        }
    }
    if (slot && *slot) return *slot == 1;
    const char* name = kind == PS3_CT_HLE ? ct_hle_name(id) : nullptr;
    int ok = !s_ct_has_include;   /* only excludes given: everything else is in */
    for (const CtRule& r : s_ct_rules)
        if (ct_rule_match(r, kind, id, name)) ok = !r.exclude;   /* last match wins */
    if (slot) *slot = ok ? 1 : 2;
    return ok;
}

/* Is [ea, ea+len) backed? The guest arena is reserved and committed on first
 * touch (a vectored handler on Windows), so a read of an untouched page would
 * commit it -- a side effect the trace must not have. */
uint32_t ct_readable(uint32_t ea, uint32_t len)
{
    if (!vm_base || ea < 0x10000u || ea >= 0xE0000000u) return 0;
    if ((uint64_t)ea + len > 0xE0000000ull) len = 0xE0000000u - ea;
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(vm_base + ea, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    const uint64_t end = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    const uint64_t want = (uint64_t)(uintptr_t)(vm_base + ea) + len;
    if (want > end) len = (uint32_t)(end - (uint64_t)(uintptr_t)(vm_base + ea));
#endif
    return len;
}

uint64_t ct_fnv(const uint8_t* p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}

void ct_put(std::string& o, const char* fmt, ...)
{
    char b[256];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) o.append(b, (size_t)(n < (int)sizeof b ? n : (int)sizeof b - 1));
}

void ct_json_str(std::string& o, const char* s)
{
    o += '"';
    for (; s && *s; s++) {
        const unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { o += '\\'; o += (char)ch; }
        else if (ch < 0x20 || ch >= 0x7F) ct_put(o, "\\u%04x", ch);
        else o += (char)ch;
    }
    o += '"';
}

void ct_write(const std::string& line)
{
    std::lock_guard<std::mutex> lk(s_ct_mu);
    if (!s_ct_file) return;
    fwrite(line.data(), 1, line.size(), s_ct_file);
    /* Flushed at least every 250 ms: a run is usually ended by killing the
     * process, and the tail is the part being looked at. */
    const uint64_t now = ct_now_us();
    if (now - s_ct_last_flush_us > 250000) { fflush(s_ct_file); s_ct_last_flush_us = now; }
}

void ct_atexit() { std::lock_guard<std::mutex> lk(s_ct_mu); if (s_ct_file) fflush(s_ct_file); }
} // namespace

extern "C" int ps3_calltrace_init(void)
{
    static std::mutex init_mu;
    std::lock_guard<std::mutex> lk(init_mu);
    if (g_ps3_calltrace >= 0) return g_ps3_calltrace;
    const char* path = getenv("PS3_CALLTRACE");
    if (!path || !*path) { g_ps3_calltrace = 0; return 0; }
    s_ct_file = fopen(path, "wb");
    if (!s_ct_file) {
        fprintf(stderr, "[calltrace] cannot open %s; tracing off\n", path);
        g_ps3_calltrace = 0; return 0;
    }
    setvbuf(s_ct_file, nullptr, _IOFBF, 1 << 20);
    if (const char* w = getenv("PS3_CALLTRACE_WIN")) s_ct_win = (uint32_t)strtoul(w, 0, 0);
    if (s_ct_win > 4096) s_ct_win = 4096;
    if (const char* m = getenv("PS3_CALLTRACE_MAX")) s_ct_max = strtoull(m, 0, 0);
    if (const char* f = getenv("PS3_CALLTRACE_FILTER")) {
        std::string all(f);
        size_t p = 0;
        while (p <= all.size()) {
            size_t q = all.find(',', p);
            if (q == std::string::npos) q = all.size();
            std::string t = all.substr(p, q - p);
            p = q + 1;
            while (!t.empty() && t[0] == ' ') t.erase(0, 1);
            while (!t.empty() && t.back() == ' ') t.pop_back();
            if (t.empty()) continue;
            CtRule r{0, PS3_CT_HLE, 0, -1, std::string(), 0};
            if (t[0] == '-') { r.exclude = 1; t.erase(0, 1); }
            if (t == "sc") r.kind = PS3_CT_SYSCALL;
            else if (t.compare(0, 3, "sc:") == 0) { r.kind = PS3_CT_SYSCALL; r.sc = atoi(t.c_str() + 3); }
            else if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X'))
                r.nid = (uint32_t)strtoul(t.c_str(), 0, 16);
            else {
                if (t.back() == '*') { r.prefix = 1; t.pop_back(); }
                r.name = t;
            }
            if (!r.exclude) s_ct_has_include = 1;
            s_ct_rules.push_back(r);
            if (q == all.size()) break;
        }
    }
    s_ct_t0_us = ct_now_us();
    std::string hdr;
    ct_put(hdr, "{\"type\":\"header\",\"schema\":\"ps3-calltrace/1\",\"side\":\"ps3recomp\",\"win\":%u,", s_ct_win);
    hdr += "\"filter\":"; ct_json_str(hdr, getenv("PS3_CALLTRACE_FILTER") ? getenv("PS3_CALLTRACE_FILTER") : "");
    hdr += "}\n";
    fwrite(hdr.data(), 1, hdr.size(), s_ct_file);
    atexit(ct_atexit);
    fprintf(stderr, "[calltrace] writing %s (window %u bytes)\n", path, s_ct_win);
    g_ps3_calltrace = 1;
    return 1;
}

extern "C" void ps3_ct_enter(ps3_ct_call* c, int kind, uint32_t id, ppu_context* ctx)
{
    CtThread& t = tl_ct;
    if (!ct_wanted(kind, id)) { t.seq++; return; }   /* still counted: seq stays a call index */
    if (s_ct_max && s_ct_count.load(std::memory_order_relaxed) >= s_ct_max) return;
    c->on = 1; c->kind = kind; c->id = id;
    c->depth = t.depth++;
    c->seq = t.seq++;
    c->t0_us = ct_now_us() - s_ct_t0_us;
    c->lr = (uint32_t)ctx->lr;
    c->frame = cellGcm_flip_request_count();
    for (int i = 0; i < 8; i++) c->args[i] = ctx->gpr[3 + i];
    c->snap = nullptr;
    if (s_ct_win && c->depth < CT_MAX_DEPTH) {
        if (!t.pool) t.pool = (uint8_t*)calloc((size_t)CT_MAX_DEPTH * 8, s_ct_win);
        if (t.pool) {
            c->snap = t.pool + (size_t)c->depth * 8 * s_ct_win;
            for (int i = 0; i < 8; i++) {
                const uint32_t ea = (uint32_t)c->args[i];
                const uint32_t n = (c->args[i] >> 32) ? 0 : ct_readable(ea, s_ct_win);
                if (n) memcpy(c->snap + (size_t)i * s_ct_win, vm_base + ea, n);
            }
        }
    }
}

extern "C" void ps3_ct_leave(ps3_ct_call* c, ppu_context* ctx)
{
    CtThread& t = tl_ct;
    t.depth = c->depth;
    const unsigned slot = (unsigned)ctx->thread_id;
    std::string o;
    o.reserve(512);
    /* First record from this OS thread: assign a unique monotonic calltrace
     * tid and emit its name. Using a monotonic tid instead of ctx->thread_id
     * avoids merging records when a thread slot is recycled after exit. */
    if (t.tid == ~0u) {
        t.tid = s_ct_next_tid.fetch_add(1, std::memory_order_relaxed);
        unsigned t2 = 0, cia = 0; const char* tn = nullptr;
        if (slot >= 1) ppu_prof_snapshot((int)slot - 1, &t2, &cia, &tn);
        ct_put(o, "{\"type\":\"thread\",\"tid\":%u,\"name\":", t.tid);
        ct_json_str(o, tn ? tn : (slot == 1 ? "main" : ""));
        o += "}\n";
    }
    const unsigned tid = t.tid;
    ct_put(o, "{\"type\":\"call\",\"tid\":%u,\"seq\":%llu,\"depth\":%d,\"t_us\":%llu,\"frame\":%u,",
           tid, (unsigned long long)c->seq, c->depth, (unsigned long long)c->t0_us, c->frame);
    if (c->kind == PS3_CT_HLE) {
        ct_put(o, "\"kind\":\"hle\",\"nid\":\"0x%08X\",\"name\":", c->id);
        const char* nm = ct_hle_name(c->id);
        ct_json_str(o, nm ? nm : "");
        ct_put(o, ",\"impl\":\"%s\",", ct_impl(c->id));
    } else {
        ct_put(o, "\"kind\":\"sc\",\"sc\":%u,", c->id);
    }
    ct_put(o, "\"lr\":\"0x%08X\",\"args\":[", c->lr);
    for (int i = 0; i < 8; i++) ct_put(o, "%s\"0x%llX\"", i ? "," : "", (unsigned long long)c->args[i]);
    ct_put(o, "],\"ret\":\"0x%llX\",\"wr\":[", (unsigned long long)ctx->gpr[3]);
    /* Written memory: per pointer argument, the runs of 4-byte words whose
     * bytes changed across the call inside its window, as [arg, offset,
     * length, data] with data in hex up to 32 bytes and "#<fnv1a64>" beyond.
     * Word-aligning runs keeps 32-bit ids/handles/addresses intact even when
     * only some bytes differed from zero. Runs closer than 8 bytes are merged. */
    int nw = 0;
    if (c->snap) {
        for (int i = 0; i < 8; i++) {
            const uint32_t ea = (uint32_t)c->args[i];
            const uint32_t n = (c->args[i] >> 32) ? 0 : ct_readable(ea, s_ct_win);
            if (!n) continue;
            const uint8_t* pre = c->snap + (size_t)i * s_ct_win;
            const uint8_t* post = vm_base + ea;
            auto word_diff = [&](uint32_t w) {
                uint32_t lim = (w + 4 < n) ? (w + 4) : n;
                for (uint32_t b = w; b < lim; b++) if (pre[b] != post[b]) return 1;
                return 0;
            };
            uint32_t k = 0;
            while (k < n) {
                if (!word_diff(k)) { k += 4; continue; }
                uint32_t s = k, e = (k + 4 < n) ? (k + 4) : n, gap = 0;
                for (uint32_t j = e; j < n; j += 4) {
                    uint32_t je = (j + 4 < n) ? (j + 4) : n;
                    if (word_diff(j)) { e = je; gap = 0; }
                    else { gap += (je - j); if (gap >= 8) break; }
                }
                ct_put(o, "%s[%d,%u,%u,\"", nw++ ? "," : "", i, s, e - s);
                if (e - s <= 32) for (uint32_t j = s; j < e; j++) ct_put(o, "%02x", post[j]);
                else ct_put(o, "#%016llx", (unsigned long long)ct_fnv(post + s, e - s));
                o += "\"]";
                k = e;
            }
        }
    }
    o += "]}\n";
    ct_write(o);
    if (s_ct_max && s_ct_count.fetch_add(1, std::memory_order_relaxed) + 1 == s_ct_max) {
        std::lock_guard<std::mutex> lk(s_ct_mu);
        if (s_ct_file) fflush(s_ct_file);
        fprintf(stderr, "[calltrace] %llu records written; stopped\n", (unsigned long long)s_ct_max);
    }
}


extern "C" void ps3_hle_call(uint32_t nid, ppu_context* ctx)
{
    ps3_ct_scope _ct(PS3_CT_HLE, nid, ctx);   /* PS3_CALLTRACE; first, so it closes last */
    if (const hle_fast_fn f = hle_fast(nid)) {
        /* The lifted import stub does not save r2, but its caller still runs
         * ld r2,0x28(r1) after the call. The full path's _TocGuard writes the
         * caller's TOC to that slot; a fast call has to as well, or a caller
         * on a fresh stack reloads r2 = 0 and reads every TOC-relative global
         * from the null page. */
        const uint64_t toc = ctx->gpr[2], sp = ctx->gpr[1];
        if (f(ctx)) { ctx->gpr[2] = toc; vm_write64(sp + 0x28, toc); return; }
    }

    /* HLE_BT_EVERY=<n>: dump the calling thread's guest stack every nth HLE
     * call it makes. WAITBT_EVERY only samples threads that are blocking on an
     * event queue, which misses a thread that stops looping while it is BUSY --
     * and "the title ran for a while and then quietly stopped advancing" is
     * exactly that shape. Every guest frame goes through HLE calls, so the last
     * dump in the log names the frame the loop was in when it stopped. */
    { static int every = -1;
      if (every < 0) { const char* e = getenv("HLE_BT_EVERY"); every = e ? atoi(e) : 0; }
      if (every > 0 && ctx) {
          static unsigned n[8] = {0};
          unsigned t = (unsigned)ctx->thread_id & 7;
          if ((n[t]++ % (unsigned)every) == 0) {
              extern void ppu_dump_guest_stack(ppu_context*, const char*);
              char tag[64];
              /* Print the REAL thread id, not the ring index: tid&7 collides
               * (1, 9 and 17 all land on slot 1) and a stack from a CRI worker
               * reads exactly like one from the main thread. That collision
               * cost a round. */
              snprintf(tag, sizeof tag, "hle#%u tid=%llu nid=0x%08X", n[t] - 1u,
                       (unsigned long long)ctx->thread_id, nid);
              ppu_dump_guest_stack(ctx, tag);
              { extern void ppu_dump_bctrl_ring(uint32_t, const char*);
                ppu_dump_bctrl_ring((uint32_t)ctx->thread_id, tag); }
          }
      } }

    /* Preserve the caller TOC (r2) across the HLE call. ELFv1 makes r2 caller-saved
     * across a cross-module call: the glink stub does `std r2,40(r1)` before jumping and
     * the caller does `ld r2,40(r1)` after. Our HLE import stubs (`ps3_hle_call(nid);
     * return;`) skip that, AND some handlers (cellSpurs* -> 0xAA6269A8 etc.) dispatch
     * into lifted libsre_ns code that returns with r2 = libsre's TOC (0x30039AB0) AND
     * clobbers the caller's reserved TOC slot at 0x28(r1) to 0. The caller's post-call
     * `ld r2,0x28(r1)` then loads 0 -> r2=0 -> every later TOC-relative load reads a null
     * base (e.g. func_002B03AC's `*(r2-0x4B34)` FMOD list head -> null -> infinite walk
     * -> no draws). Snapshot the caller r2+sp now and restore BOTH the live r2 and the
     * ABI slot on every exit path (offset 40 = 0x28 is the reserved TOC doubleword). */
    /* It also closes the PS3_FTRACE span of the call: a thread blocked in an
     * import (a file read, a SPURS wait) shows up nowhere else. */
    struct _TocGuard { ppu_context* c; uint64_t toc, sp, ft0; uint32_t nid, lr;
        ~_TocGuard(){ c->gpr[2] = toc; vm_write64(sp + 0x28, toc);
                      unsigned t = (unsigned)c->thread_id;
                      if (t < PS3_HLE_INFLIGHT_MAX) g_hle_inflight[t] = nullptr;
                      if (ft0) { const uint64_t t1 = ps3_ft_now();
                                 if (t1 - ft0 >= ps3_ft_min_ns())
                                     ps3_ft_span(PS3_FT_HLE, t, nid, lr, ft0, t1); } }
    } _tg{ ctx, ctx->gpr[2], ctx->gpr[1], PS3_FT_ON() ? ps3_ft_now() : 0, nid, (uint32_t)ctx->lr };
    /* Deliver any pending vblank/flip tick on THIS (guest) thread, serialized with
     * guest execution -- the vblank ticker only marks ticks pending; the handlers
     * run here so guest code never executes concurrently on the ticker thread. */
    if (ppu_gcm_pump) ppu_gcm_pump();

    /* YDKJ_TUNERFIX (at the top so it wins over any registered handler): the
     * profiler-presence query sysPrxForUser 0xE0998DBF, called by libsre
     * _cellSpursIsLaunchedFromTuner (0x3000D318), must return 0x8001112E ("profiler not
     * loaded") on a normal run. Anything else trips the usertrace.c:123 assert AND makes
     * the fn report "launched from tuner", so the caller runs tuner/trace setup that fails
     * with CELL_SPURS_CORE_ERROR_STAT -> the SPURS task workload never attaches. */
    if (nid == 0xE0998DBFu && getenv("YDKJ_TUNERFIX")) {
        ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001112E;
        static int _tn = 0; if (PS3_LOG_FIRST(_tn, 3))
            fprintf(stderr, "[TUNERFIX] sysPrxForUser 0xE0998DBF -> 0x8001112E (profiler not loaded)\n");
        return;
    }
    /* Guest-PC breadcrumb for the sampling profiler (see lv2_syscall). */
    ppu_prof_stamp(ctx, ppu_prof_resolve_host(__builtin_return_address(0)));
    g_last_hle_nid = nid;
    /* Stamp the NAME here too, not only where a handler is found below.
     *
     * These are read as a pair -- the watchdog prints "last HLE call = <nid>
     * (<name>)" -- but they were written at different points: the nid on every
     * dispatch, the name only when a handler resolved. So an UNIMPLEMENTED nid
     * advanced the number and left the previous implemented call's name behind,
     * and the pair printed as one confident fact.
     *
     * Guitar Hero III wedges on sys_spinlock_unlock (0x5267CB35) and the
     * watchdog reported it as "cellPadInit" -- which for a game that needs a
     * guitar controller is an extremely convincing wrong answer. Placeholder
     * now, overwritten with the real name once the handler is known. */
    g_last_hle_name = "(unimplemented)";

    /* Boot trace: log the first N HLE calls (PS3_HLE_TRACE=N). Invaluable for
     * new-SDK bring-up (e.g. PSL1GHT) where the failure is "nothing happens". */
    static int s_trace = -2;
    if (s_trace == -2) { const char* e = getenv("PS3_HLE_TRACE"); s_trace = e ? atoi(e) : 0; }
    if (s_trace > 0) {
        s_trace--;
        fprintf(stderr, "[HLETRACE] nid=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X lr=0x%08X\n",
                nid, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4],
                (uint32_t)ctx->gpr[5], (uint32_t)ctx->lr);
    }
    /* PS3_HLE_ARGS=<nid-hex>: dump the full PPC64 argument register set (r3-r10)
     * for one import. PS3_HLE_TRACE only shows r3-r5, which is not enough to tell
     * a MISDECLARED HLE prototype from a guest passing bad values -- the two look
     * identical from the callee side, and getting it wrong silently shifts every
     * argument after the mistake. */
    { static long s_ha = -1;
      if (s_ha < 0) { const char* e = getenv("PS3_HLE_ARGS");
                      s_ha = e ? (long)strtoul(e, 0, 16) : 0; }
      if (s_ha && nid == (uint32_t)s_ha) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 6))
          fprintf(stderr, "[hle-args] nid=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X "
                          "r7=0x%08X r8=0x%08X r9=0x%08X r10=0x%08X lr=0x%08X\n",
                  nid, (uint32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5],
                  (uint32_t)ctx->gpr[6], (uint32_t)ctx->gpr[7], (uint32_t)ctx->gpr[8],
                  (uint32_t)ctx->gpr[9], (uint32_t)ctx->gpr[10], (uint32_t)ctx->lr);
      } }

    /* sys_process_exit (abort path): dump the guest back-chain so we see WHO aborted.
     * Always-on for a NONZERO exit code (error/abort) -- the rare loader-thread
     * abort is usually a race that will not reproduce on demand, so capture it
     * whenever it fires. Clean code=0 exits (normal shutdown) stay quiet;
     * PS3_EXIT_CHAIN=1 dumps those too. */
    if (nid == 0xE6F2C1E7u && ((uint32_t)ctx->gpr[3] != 0 || getenv("PS3_EXIT_CHAIN"))) {
        uint32_t sp = (uint32_t)ctx->gpr[1];
        fprintf(stderr, "[exit-chain] code=0x%X lr=0x%08X sp=0x%08X\n", (uint32_t)ctx->gpr[3], (uint32_t)ctx->lr, sp);
        /* Scan the guest stack for words in the lifted code range — saved return
         * addresses; a lifted func name IS its guest addr. (back-chain LR slots are
         * 0 under the DRAIN/fragment model, so scan instead of walk.) */
        { uint32_t prev=0; int found=0; char b[1600]; int p=snprintf(b,sizeof b,"[exit-chain] codeptrs:");
          for(uint32_t a=sp; a<sp+0x3000 && a<0x0FF00000u && found<60; a+=4){ uint32_t v=vm_read32(a);
            if(((v>=0x00010000u&&v<0x00900000u)||(v>=0x30000000u&&v<0x30100000u)) && v!=0x008969A8u){
              if(v!=prev){ p+=snprintf(b+p,sizeof(b)-p," %08X",v); prev=v; found++; } } }
          fprintf(stderr,"%s\n",b); }
#ifdef _WIN32
        { void* bt[40]; unsigned short fr=RtlCaptureStackBackTrace(0,40,bt,0);
          char* mb=(char*)GetModuleHandleA(0); char line[1100]; int p=snprintf(line,sizeof line,"[exit-chain] HOST-bt rva:");
          for(int i=0;i<fr;i++) p+=snprintf(line+p,sizeof(line)-p," %llX",(unsigned long long)((char*)bt[i]-mb));
          fprintf(stderr,"%s\n",line); }
#endif
    }
    /* PPC64 ELFv1 cross-module ABI: the caller restores its TOC right after the
     * call with `ld r2, 0x28(r1)`, expecting the import stub to have saved the
     * caller's r2 into that slot. The real .lib.stub trampoline did this; the
     * lifted --hle-stubs body (ps3_hle_call) doesn't, so without this every
     * import call leaves the caller with a garbage r2 -> all later TOC-relative
     * loads (the C++ ctor list, globals, ...) read garbage -> boot corruption. */
    /* FLOW_NOSPILL: with the lifted code using a constant main TOC (--main-toc/TOCFIX),
     * the caller no longer reads [r1+0x28] to restore r2, so this ABI TOC-spill is
     * unnecessary — and in the frameless-cascade it can clobber a caller frame slot
     * (e.g. the deserializer's this-pointer). Skip it to test that theory. */
    { static int _ns=-1; if(_ns<0)_ns=getenv("FLOW_NOSPILL")?1:0;
      if(!_ns) vm_write64(ctx->gpr[1] + 0x28, ctx->gpr[2]); }

    /* Real libsre (loaded PRX) takes priority over the HLE stub -- EXCEPT for NIDs
     * listed in YDKJ_FORCE_HLE (comma-separated hex). Some LLE entry points fail
     * against our partially-modelled SPURS state and the CALLER ASSERTS on it:
     * YDKJ's CRI calls _cellSpursEventFlagInitialize (0x5EF96465), libsre returns
     * 0x80410910 (CELL_SPURS_TASK_ERROR_STAT), and CRI's own
     * "CellSpursTaskset.cc:423: ret == CELL_OK -- assertion failed" kills its
     * taskset init => the movie decode task is never created. Forcing the HLE
     * (which succeeds) lets the caller proceed. */
    {
        uint32_t opd = prx_resolve_export(nid);
        if (opd) {
            static const char* s_force = (const char*)1;
            if (s_force == (const char*)1) s_force = getenv("YDKJ_FORCE_HLE");
            if (s_force && *s_force) {
                char want[16]; snprintf(want, sizeof want, "%08X", nid);
                /* case-insensitive substring match on the 8-hex-digit NID */
                for (const char* p2 = s_force; *p2; p2++) {
                    int k = 0;
                    while (k < 8 && p2[k] &&
                           (p2[k] == want[k] ||
                            (p2[k] >= 'a' && p2[k] - 32 == want[k]))) k++;
                    if (k == 8) {
                        /* CRI exception: cellSpursEventFlagInitialize (0x5EF96465) is
                         * force-HLE'd because libsre's version STAT'd and tripped CRI's
                         * CellSpursTaskset.cc:423 assertion -- but that was before the
                         * taskset/attr fixes. The HLE stub does NOT stamp the eventFlag's
                         * +0xC=0xFF magic that the create-task pre-check (0x300158C4) then
                         * requires, so the CRI create STATs. Route ONLY the cri event flag
                         * (r4 == YDKJ_CRI_EVFLAG, default 0x006B4600) to real libsre so it
                         * stamps +0xC=0xFF and the create passes; keep the audio flags on
                         * the HLE stub (their create STAT is tolerated -- routing them makes
                         * the game wait for the audio SPU task we don't dispatch -> hang). */
                        if (nid == 0x5EF96465u) {
                            const char* ce = getenv("YDKJ_CRI_EVFLAG");
                            uint32_t crif = ce ? (uint32_t)strtoul(ce, 0, 16) : 0x006B4600u;
                            static int _cd=0; if(getenv("SPURS_TRACE") && PS3_LOG_FIRST(_cd, 4)) fprintf(stderr,
                                "[EVFLAG] 0x5EF96465 r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X\n",
                                (uint32_t)ctx->gpr[3],(uint32_t)ctx->gpr[4],(uint32_t)ctx->gpr[5],(uint32_t)ctx->gpr[6]);
                            /* the eventFlag EA can be r3/r4/r5 depending on the (public vs _internal)
                             * variant behind this NID; the cri flag is a unique address so match any. */
                            if ((uint32_t)ctx->gpr[3] == crif || (uint32_t)ctx->gpr[4] == crif ||
                                (uint32_t)ctx->gpr[5] == crif) {
                                static int _c=0; if(PS3_LOG_FIRST(_c, 2)) fprintf(stderr,
                                    "[FORCE-HLE] cri eventflag 0x%08X -> REAL libsre (stamps +0xC=0xFF)\n", crif);
                                break;   /* keep opd (libsre); do NOT force HLE */
                            }
                        }
                        static int _n = 0;
                        if (PS3_LOG_FIRST(_n, 8))
                            fprintf(stderr, "[FORCE-HLE] nid=0x%08X: bypassing libsre, using HLE\n", nid);
                        opd = 0;   /* fall through to the HLE handler below */
                        break;
                    }
                }
            }
        }
        if (opd) {
            uint32_t code = vm_read32(opd);
            uint32_t toc  = vm_read32(opd + 4);
            { static int64_t st=-2; if(st==-2){const char*e=getenv("SPURS_TRACE"); st=e?1:0;}
              if (st) fprintf(stderr, "[SPURSTRACE] nid=0x%08X -> libsre code=0x%08X  r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X lr=0x%08X\n",
                  nid, code, (uint32_t)ctx->gpr[3],(uint32_t)ctx->gpr[4],(uint32_t)ctx->gpr[5],(uint32_t)ctx->gpr[6],(uint32_t)ctx->lr);
              /* CRI task-arg trace: _cellSpursTaskAttributeInitialize (0xB8474EFF) carries the
               * CellSpursTaskArgument (16B). Dump all 8 arg regs + the r9/r10 targets so we can
               * find which game value becomes the task's r3 (wrong vs the RPCS3 dump). */
              if (st && nid==0xB8474EFFu) { extern uint8_t* vm_base;
                  fprintf(stderr,"[TASKARG] 0xB8474EFF r3..r10= %08X %08X %08X %08X %08X %08X %08X %08X (lr=0x%08X)\n",
                      (uint32_t)ctx->gpr[3],(uint32_t)ctx->gpr[4],(uint32_t)ctx->gpr[5],(uint32_t)ctx->gpr[6],
                      (uint32_t)ctx->gpr[7],(uint32_t)ctx->gpr[8],(uint32_t)ctx->gpr[9],(uint32_t)ctx->gpr[10],(uint32_t)ctx->lr);
                  for (int rr=9; rr<=10; rr++){ uint32_t p=(uint32_t)ctx->gpr[rr];
                      if (p>=0x10000 && p<0x0F000000u){ fprintf(stderr,"[TASKARG]   r%d@0x%08X:",rr,p);
                          for(int k=0;k<0x20;k+=4) fprintf(stderr," %08X",
                              (vm_base[p+k]<<24)|(vm_base[p+k+1]<<16)|(vm_base[p+k+2]<<8)|vm_base[p+k+3]);
                          fprintf(stderr,"\n"); } } }
              /* Dump the struct state at the failing task-attach calls: libsre 0x300158C4
               * (nid 0x87630976) STATs unless struct+0xC==0xFF & +0xE in{1,3}; 0x30015AA4
               * (0x22AAB31D) validates the same struct. Show what our recomp left there. */
              if (st && (nid==0x87630976u || nid==0x22AAB31Du)) {
                  extern void ppu_guest_callstack(const char*);
                  ppu_guest_callstack(nid==0x87630976u?"CREATE-nid":"INIT-nid");
                  extern uint8_t* vm_base; uint32_t s3=(uint32_t)ctx->gpr[3];
                  #define _RW(o) ((vm_base[s3+(o)]<<24)|(vm_base[s3+(o)+1]<<16)|(vm_base[s3+(o)+2]<<8)|vm_base[s3+(o)+3])
                  /* Full task-descriptor dump: +0xC state(need FF), +0xE type, +0x74/+0x7C
                   * handles (the helper 0x3000b140 does an atomic on *(+0x74)+0xda8 -> if 0,
                   * garbage), +0x4/+0x7 stamp preconds. */
                  fprintf(stderr, "  [state] struct@0x%08X:", s3);
                  for (uint32_t o=0; o<0x80; o+=16) {
                      fprintf(stderr, " |+%02X:", o);
                      for (uint32_t k=0;k<16;k+=4) fprintf(stderr, "%08X ", _RW(o+k));
                  }
                  fprintf(stderr, "\n    +0C=%02X(need FF) +0E=%02X +74=%08X +7C=%08X\n",
                      vm_base[s3+0xC], vm_base[s3+0xE], _RW(0x74), _RW(0x7C));
                  /* The helper 0x3000b140 does a bitmap atomic on taskset(+0x74)+0xda8 --
                   * the task-slot free bitmap CreateTaskset should have initialized. Dump it. */
                  uint32_t ts = _RW(0x74);
                  if (ts >= 0x40000000u && ts < 0x50000000u) {
                      #define _RT(o) ((vm_base[ts+(o)]<<24)|(vm_base[ts+(o)+1]<<16)|(vm_base[ts+(o)+2]<<8)|vm_base[ts+(o)+3])
                      fprintf(stderr, "    taskset@0x%08X +0xda8 slot-bitmap: %08X %08X %08X %08X | +0x00:%08X +0x08:%08X\n",
                          ts, _RT(0xda8), _RT(0xdac), _RT(0xdb0), _RT(0xdb4), _RT(0x00), _RT(0x08));
                      #undef _RT
                  }
                  #undef _RW
              }
            }
            /* YDKJ_FORCEATTR (test): the create-task nid 0x87630976 (libsre 0x300158C4)
             * STATs because the task-attr struct(r3)+0xC != 0xFF -- the game runs create
             * before the attr-init (0x22AAB31D) that stamps it (a game-side vtable ordering
             * mis-lift). Force +0xC=0xFF here to test whether the task then creates + the
             * workload attaches + the cri decode runs (papering the ordering to probe the
             * NEXT gate). */
            if (nid==0x87630976u && getenv("YDKJ_FORCEATTR")) {
                extern uint8_t* vm_base; uint32_t s3=(uint32_t)ctx->gpr[3];
                if (vm_base[s3+0xC]!=0xFF) { vm_base[s3+0xC]=0xFF;
                    static int _f=0; if(PS3_LOG_FIRST(_f, 4)) fprintf(stderr,"[FORCEATTR] forced struct 0x%08X +0xC=0xFF before create-task\n",s3); }
            }
            /* YDKJ_GUESTINIT: the create-task (0x87630976) runs BEFORE the game's own
             * init of its task descriptor (r3), so descriptor+0xC != 0xFF -> STAT. Eagerly
             * invoke the REAL init (0x22AAB31D) on the descriptor first via the guest-caller
             * (ppu_guest_call runs it in a scratch ctx, so the create's args survive). This
             * does the FULL init incl. the task-slot alloc syscall -- unlike the raw +0xC
             * force (FORCEATTR) that hung -- then create proceeds against a valid descriptor. */
            if (nid==0x87630976u && getenv("YDKJ_GUESTINIT")) {
                extern uint8_t* vm_base; uint32_t desc=(uint32_t)ctx->gpr[3];
                /* YDKJ_GUESTINIT_CRI: scope the eager-init to the CRI/movie create only
                 * (taskset r4=0x40131000); leave the audio create (r4=0x4000C900) to its
                 * tolerated STAT so the legal screen still renders while we test the movie. */
                uint32_t _ts=(uint32_t)ctx->gpr[4];
                if (getenv("YDKJ_GUESTINIT_CRI") && _ts!=0x40131000u) { /* skip audio */ }
                else if (vm_base[desc+0xC]!=0xFF) {
                    uint32_t iopd = prx_resolve_export(0x22AAB31Du);
                    static int _g=0; if(PS3_LOG_FIRST(_g, 6)) fprintf(stderr,"[GUESTINIT] pre-init descriptor 0x%08X via 0x22AAB31D (opd=0x%08X) before create-task\n", desc, iopd);
                    if (iopd) { ppu_guest_call(iopd, desc, 1, 8, 0x398, 0, 0, 0, 0);
                        if(_g<=6) fprintf(stderr,"[GUESTINIT] after pre-init: descriptor 0x%08X +0xC=0x%02X\n", desc, vm_base[desc+0xC]); }
                }
            }
            /* CRI_ATTR: the real task-add libsre_func_30012310 (nid 0x1D46FEDF) STATs
             * 0x80410902 unless *(u32*)(r5+0)==1 -- r5 is the task-attribute struct the
             * game builds on the stack. Dump it to see how the game left it. */
            if (nid==0x1D46FEDFu && getenv("SPURS_TRACE")) {
                extern uint8_t* vm_base; uint32_t a5=(uint32_t)ctx->gpr[5], a4=(uint32_t)ctx->gpr[4];
                #define _RD(b,o) ((vm_base[(b)+(o)]<<24)|(vm_base[(b)+(o)+1]<<16)|(vm_base[(b)+(o)+2]<<8)|vm_base[(b)+(o)+3])
                static int _a=0; if(PS3_LOG_FIRST(_a, 2)) fprintf(stderr,
                    "[CRI_ATTR] task-add r3(taskset)=0x%08X r4=0x%08X r5(attr)=0x%08X r6(elf)=0x%08X\n"
                    "           attr[0..0x1C]= %08X %08X %08X %08X %08X %08X %08X %08X  (attr[0] must be 1)\n",
                    (uint32_t)ctx->gpr[3],a4,a5,(uint32_t)ctx->gpr[6],
                    _RD(a5,0),_RD(a5,4),_RD(a5,8),_RD(a5,0xC),_RD(a5,0x10),_RD(a5,0x14),_RD(a5,0x18),_RD(a5,0x1C));
                #undef _RD
            }
            /* cellSpursEventFlagAttachLv2EventQueue (0x22AAB31D) validates the
             * event flag at r3 and returns CELL_SPURS_CORE_ERROR_PERM (0x80410909)
             * unless the direction byte at +0xE is 1 (SPU2PPU) or 3 (ANY2ANY) --
             * the check is plainly visible in lifted libsre at 0x30015AB4.
             *
             * YDKJ attaches a flag that _cellSpursEventFlagInitialize (0x5EF96465)
             * never ran on: the title imports that NID but never calls it, so +0xE
             * holds whatever the allocation left. Those four PERMs are why the
             * title shuts the taskset down without ever creating a task, which is
             * why no workload is ever READY and the SPU kernel has nothing to run.
             *
             * Logged whenever SPURS_TRACE is on. YDKJ_EVFLAG_DIR=<1|3> stamps a
             * valid direction to find the NEXT gate -- a probe, not a fix: the real
             * answer is to make the title's own event-flag init run. */
            if (nid == 0x22AAB31Du) {
                extern uint8_t* vm_base;
                uint32_t ef = (uint32_t)ctx->gpr[3];
                if (vm_base && ef) {
                    uint8_t dir = vm_base[ef + 0xE];
                    static int _el = 0;
                    if (getenv("SPURS_TRACE") && _el < 8) { _el++;
                        fprintf(stderr, "[EVFLAG] attach flag=0x%08X +0C=%02X +0D=%02X "
                                        "+0E=%02X (needs 1 or 3)\n",
                                ef, vm_base[ef+0xC], vm_base[ef+0xD], dir);
                        fflush(stderr); }
                    const char* _ed = getenv("YDKJ_EVFLAG_DIR");
                    /* YDKJ_EVFLAG_INIT=1: run Sony's OWN initializer on the flag
                     * rather than stamping bytes. Stamping +0xE only walks to the
                     * next zero field -- it turned PERM (0x80410909) into
                     * NULL_POINTER (0x80410911) -- because these flags are wholly
                     * uninitialised, not one byte short.
                     *
                     * _cellSpursEventFlagInitialize (0x5EF96465, libsre 0x30015758)
                     * is imported by the title and exported by libsre, but never
                     * called: r3=spurs, r4=taskset, r5=eventFlag, r6=clearMode,
                     * r7=direction (five args: r3..r7, confirmed from libsre 0x30015760). Same eager-init trick as
                     * YDKJ_GUESTINIT above. Direction from YDKJ_EVFLAG_DIR (3 =
                     * ANY2ANY by default; 1 = SPU2PPU).
                     *
                     * MEASURED: this does write the struct (+0C=FF +0D=00 +0E=03),
                     * but it makes things WORSE, and the reason is informative.
                     * 0x22AAB31D is itself the claim step: it lwarx's the byte at
                     * +0xC, returns STAT if it is already 0xFF, and otherwise
                     * stamps 0xFF to claim the flag. Pre-running 0x5EF96465 sets
                     * +0xC=0xFF first, so the claim then sees its own stamp.
                     *
                     * Error walk, direction-stamp only vs eager-init:
                     *   nothing      -> 0x80410909 PERM          (+0xE == 0)
                     *   DIR only     -> 0x80410911 NULL_POINTER  (a later field is 0)
                     *   eager init   -> 0x8041090F STAT          (self-inflicted)
                     * So DIR-only is the furthest, and the real gap is that the
                     * title never fills +0xD/+0xE and the pointer field the claim
                     * dereferences. That code is title-side, not libsre. */
                    if (getenv("YDKJ_EVFLAG_INIT") && dir != 1 && dir != 3) {
                        extern uint32_t g_ydkj_real_spurs_ea, g_ydkj_real_taskset_ea;
                        uint32_t iopd = prx_resolve_export(0x5EF96465u);
                        uint32_t want = (_ed && _ed[0] == (char)49) ? 1u : 3u;
                        static int _ei = 0;
                        if (iopd) {
                            const int first = PS3_LOG_FIRST(_ei, 6);
                            if (first) {
                                fprintf(stderr, "[EVFLAG] eager _cellSpursEventFlagInitialize"
                                                " flag=0x%08X spurs=0x%08X taskset=0x%08X dir=%u\n",
                                        ef, g_ydkj_real_spurs_ea, g_ydkj_real_taskset_ea, want);
                                fflush(stderr); }
                            ppu_guest_call(iopd, g_ydkj_real_spurs_ea, g_ydkj_real_taskset_ea,
                                           ef, 0, want, 0, 0, 0);
                            if (first) {
                                fprintf(stderr, "[EVFLAG] after init: +0C=%02X +0D=%02X +0E=%02X\n",
                                        vm_base[ef+0xC], vm_base[ef+0xD], vm_base[ef+0xE]);
                                fflush(stderr); }
                        } else if (PS3_LOG_FIRST(_ei, 2)) {
                            fprintf(stderr, "[EVFLAG] 0x5EF96465 not resolvable via the PRX registry\n");
                        }
                    }
                    if (_ed && dir != 1 && dir != 3) {
                        vm_base[ef + 0xE] = (uint8_t)((_ed[0] == (char)49) ? 1 : 3);
                        static int _es = 0;
                        if (PS3_LOG_FIRST(_es, 4)) {
                            fprintf(stderr, "[EVFLAG] stamped +0E=%u on 0x%08X\n",
                                    vm_base[ef+0xE], ef);
                            fflush(stderr); }
                    }
                }
            }
            uint32_t _cap_ts = (nid==0x87630976u) ? (uint32_t)ctx->gpr[4] : 0; /* taskset EA before the call clobbers r4 */
            ctx->gpr[2] = toc;            /* libsre's own TOC */
            ctx->ctr    = code;
            /* FLOW_REENTRY_ISO: the libsre fn re-enters lifted guest code at the PPU
             * caller's r1; if it (or a frameless mid-entry inside it) runs at an
             * overlapping frame, its stores clobber the caller's live frame (the
             * deserializer this-ptr corruption). Drop r1 to a fresh guard slice so the
             * re-entered frame can never overlap the caller. Args are in regs (ABI);
             * results go via r3 / guest pointers, so isolating the frame is safe. */
            /* Default ON: without isolation the libsre fn runs at the caller's r1 and
             * its prologue `std r2,40(r1)` clobbers the caller's reserved TOC slot at
             * 0x28(r1) -> caller reloads r2=0 -> null TOC -> func_002B03AC spin -> no
             * draws. Isolating r1 to a fresh slice keeps the caller frame intact.
             * Opt out with YDKJ_NO_REENTRY_ISO=1. */
            { static int _ri=-1; if(_ri<0){ const char* e=getenv("YDKJ_NO_REENTRY_ISO"); _ri = (e && e[0]=='1') ? 0 : 1; }
              if(_ri){ uint64_t _sr1=ctx->gpr[1]; ctx->gpr[1]=(ctx->gpr[1]-0x1000)&~0xFull;
                /* Arguments past the eighth are NOT in registers: the callee reads
                 * them from the parameter save area at its entry r1 + 0x30 (+0x70
                 * for the ninth). Carry the caller's area into the new frame, or a
                 * 9+-argument export reads an empty frame (#664:
                 * _cellSpursCreateJobQueue got a NULL priority table).
                 * shortcut: 0x100 bytes = 32 doublewords, i.e. up to 24 stack
                 * arguments; widen if an export ever takes more. */
                { extern uint8_t* vm_base;
                  memmove(vm_base + (uint32_t)ctx->gpr[1] + 0x30, vm_base + (uint32_t)_sr1 + 0x30, 0x100); }
                ps3_indirect_call(ctx); ctx->gpr[1]=_sr1; }
              else ps3_indirect_call(ctx); }       /* -> registered lifted libsre fn; r3=ret */
            /* A real PRX serving this import is a different implementation of it,
             * so it gets its own prefix rather than reading as the HLE stub. */
            ps3_msf("prx:0x%08X", nid);
            { static int64_t st=-2; if(st==-2){const char*e=getenv("SPURS_TRACE"); st=e?1:0;}
              if (st) fprintf(stderr, "[SPURSTRACE] nid=0x%08X RETURNED r3=0x%08X\n",
                  nid, (uint32_t)ctx->gpr[3]);
              /* After a create-task (0x87630976), scan the taskset TaskInfo array to see
               * WHICH taskId the real libsre create actually populated (elf!=0). Our
               * CRI_INTERP dispatch hardcodes task 0; if create used a different slot we'd
               * read task 0's empty elf=0. _cap_ts was the r4 taskset before the call. */
              /* YDKJ_CRI_CREATE_OK: the cri caller func_00331DA4 checks create's return
               * and BAILS on the STAT (0x8041090F) -> it never calls the ELF-carrying init
               * (0x22AAB31D, r6=0x004F5F80 = movie image 22) that actually sets up the task.
               * Force ONLY create's return value to success -- leave the descriptor pristine
               * (unlike FORCEATTR/GUESTINIT, which mutate +0xC and make the real ELF-init
               * STAT as already-init) -- so the game proceeds to the ELF-init on a clean
               * descriptor. Scoped to the cri taskset (0x40131000). */
              if (nid==0x87630976u && _cap_ts==0x40131000u && (uint32_t)ctx->gpr[3]==0x8041090Fu
                  && getenv("YDKJ_CRI_CREATE_OK")) {
                  ctx->gpr[3]=0; static int _co=0;
                  if(PS3_LOG_FIRST(_co, 2)) fprintf(stderr,"[CRI_CREATE_OK] forced cri create return 0 (descriptor pristine) so ELF-init can run\n");
              }
              extern uint64_t vm_read64(uint64_t a);
              if (st && nid==0x87630976u && _cap_ts) {
                  fprintf(stderr,"[TSDUMP] taskset 0x%08X after create (r3=0x%08X): ready=%08X.%08X run=%08X.%08X\n",
                      _cap_ts,(uint32_t)ctx->gpr[3],
                      vm_read32(_cap_ts+0x10),vm_read32(_cap_ts+0x14),
                      vm_read32(_cap_ts+0x00),vm_read32(_cap_ts+0x04));
                  for (uint32_t t=0;t<16;t++){ uint32_t ti=_cap_ts+0x80+t*48;
                      uint64_t elf=vm_read64(ti+0x10);
                      if (elf) fprintf(stderr,"[TSDUMP]   task %u: elf=0x%llX args=%08X %08X %08X %08X ctx=0x%llX\n",
                          t,(unsigned long long)elf,vm_read32(ti+0),vm_read32(ti+4),vm_read32(ti+8),vm_read32(ti+12),
                          (unsigned long long)vm_read64(ti+0x18)); }
              } }
            /* cellSpursInitialize (0xACFC8DBC) just returned -> the CellSpurs
             * instance is now populated; spawn the lifted SPURS SPU kernel against
             * it (flОw libsre never calls group_start; spawning during init reads
             * an empty context and recurses to a stack overflow). Defined weak
             * at the top of this file, so a build without flow_spurs_kernel.c
             * links and this call is a no-op. */
            if (nid == 0xACFC8DBCu) {
                if (getenv("FLOW_SPURSKERNEL"))
                    flow_spurs_kernel_spawn_postinit();
            }
            return;
        }
    }

    const HleSlot* hs = hle_slot(nid);
    if (hs->ctx_i >= 0) {
            const uint32_t i = (uint32_t)hs->ctx_i;
            ps3_msf("hle:%s", g_ctx[i].name);
            /* Record the name here too. This loop dispatches every
             * ps3_hle_register_ctx handler -- which is the whole sysPrxForUser
             * and CRT surface: spinlocks, lwmutex, thread and fs ops -- and it
             * returned without touching g_last_hle_name or the in-flight slot.
             * So for a title wedged anywhere in that surface the watchdog named
             * whichever TABLE handler ran last instead, with total confidence.
             *
             * Guitar Hero III wedges in sys_spinlock_unlock and was reported as
             * "cellPadInit", which for a game that needs a guitar controller is
             * a very convincing wrong answer to chase. */
            g_last_hle_name = g_ctx[i].name;
            { unsigned t = (unsigned)ctx->thread_id;
              if (t < PS3_HLE_INFLIGHT_MAX) g_hle_inflight[t] = g_ctx[i].name; }
            g_ctx[i].fn(ctx);
            { unsigned t = (unsigned)ctx->thread_id;
              if (t < PS3_HLE_INFLIGHT_MAX) g_hle_inflight[t] = nullptr; }
            return;
        }

    ps3_nid_entry* e = hs->tab_i >= 0 ? &g_hle_nids.entries[hs->tab_i] : nullptr;
    if (!e || !e->handler) {
        /* Recorded before the diagnostic paths below, several of which return
         * early. An import moving between resolved and unresolved is exactly the
         * kind of change the gate exists to catch. */
        ps3_msf("hle:unresolved:0x%08X", nid);
        /* YDKJ_TUNERFIX: sysPrxForUser 0xE0998DBF is the profiler-presence query called
         * by libsre _cellSpursIsLaunchedFromTuner (0x3000D318). On a normal (non-tuner)
         * run it must return 0x8001112E ("profiler not loaded"); an unresolved-NID error
         * instead trips the usertrace.c:123 assert AND makes the fn return "launched=1",
         * so the caller does tuner/trace setup that fails with CELL_SPURS_CORE_ERROR_STAT
         * -> the SPURS task workload never attaches -> no movie decode. Return not-loaded. */
        if (nid == 0xE0998DBFu && getenv("YDKJ_TUNERFIX")) {
            ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)0x8001112E;
            static int _tn = 0; if (PS3_LOG_FIRST(_tn, 3))
                fprintf(stderr, "[TUNERFIX] sysPrxForUser 0xE0998DBF -> 0x8001112E (profiler not loaded)\n");
            return;
        }
        /* cellSaveData call-shape capture: dump r3-r10 + resolve r7/r8 as OPD
         * callbacks (statCallback/fileCallback) to learn the cellSaveDataAutoLoad2
         * protocol so it can be implemented. */
        /* YDKJ_SAVEDATA: minimal cellSaveDataAutoLoad2 (NID 0xCDC6AEFD). The game
         * auto-loads its "BLUS30569-AUTO-" save; unimplemented = null completion =
         * state never transitions. Implement the no-save/new-user path: invoke the
         * game's statCallback (r8 OPD) with a CellSaveDataStatGet{isNewData=1}, honor
         * its result, return CELL_SAVEDATA_RET_OK(0). Legit HLE (real first-run behavior). */
        if (nid==0xCDC6AEFDu) { static int _sdi=-1; if(_sdi<0)_sdi=getenv("YDKJ_SAVEDATA")?1:0;
          if(_sdi){ static int _once=0; if(PS3_LOG_FIRST(_once, 2)){
            uint32_t statCb=(uint32_t)ctx->gpr[8];               /* statCallback OPD */
            uint32_t SC=0x02000000u, SG=0x02000100u, SS=0x02000900u; /* scratch structs */
            for(uint32_t a=0x02000000u;a<0x02001000u;a+=4) vm_write32(a,0);
            /* CellSaveDataStatGet: hddFreeSizeKB@0, isNewData@4, dir@8(dirStat), getParam@0x40 */
            vm_write32(SG+0x00, 0x100000);   /* hddFreeSizeKB */
            vm_write32(SG+0x04, 1);          /* isNewData = 1 (no existing save) */
            /* copy dirName ("BLUS30569-AUTO-") into dir.dirName @ 0x08+0x18=0x20 */
            { uint32_t src=(uint32_t)ctx->gpr[5]; for(int i=0;i<31;i++){ uint32_t w=vm_read32((src+i)&~3u); uint8_t b=(w>>((3-((src+i)&3))*8))&0xFF; vm_write32((SG+0x20+i)&~3u, (vm_read32((SG+0x20+i)&~3u) & ~(0xFFu<<((3-((SG+0x20+i)&3))*8))) | ((uint32_t)b<<((3-((SG+0x20+i)&3))*8))); if(!b)break; } }
            fprintf(stderr,"[SAVEDATA-HLE] cellSaveDataAutoLoad2: calling game statCallback OPD=0x%08X (isNewData=1)\n",statCb);
            uint64_t r=ppu_guest_call(statCb, SC, SG, SS, 0, 0, 0, 0, 0);
            int32_t cbres=(int32_t)vm_read32(SC+0x00);
            fprintf(stderr,"[SAVEDATA-HLE] statCallback returned r3=0x%llX cbResult->result=%d -> returning OK\n",(unsigned long long)r,cbres);
            ctx->gpr[3]=0; /* CELL_SAVEDATA_RET_OK */
            return;
          } } }
        if (nid==0xCDC6AEFDu || nid==0x27CB8BC2u) { static int _sd=0; if(PS3_LOG_FIRST(_sd, 3)){
            extern uint32_t vm_read32(uint64_t);
            uint32_t r7=(uint32_t)ctx->gpr[7], r8=(uint32_t)ctx->gpr[8];
            uint32_t r7c=r7?vm_read32(r7):0, r8c=r8?vm_read32(r8):0;
            fprintf(stderr,"[SAVEDATA] nid=0x%08X r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X r7(statCb OPD)=0x%08X->code=func_%08X r8(fileCb OPD)=0x%08X->code=func_%08X r9=0x%08X r10=0x%08X\n",
                nid,(uint32_t)ctx->gpr[3],(uint32_t)ctx->gpr[4],(uint32_t)ctx->gpr[5],(uint32_t)ctx->gpr[6],r7,r7c,r8,r8c,(uint32_t)ctx->gpr[9],(uint32_t)ctx->gpr[10]);
            /* if r4 is a dirName string, dump it */
            uint32_t r4=(uint32_t)ctx->gpr[4]; if(r4>0x10000&&r4<0x10000000){ char nm[32]; for(int i=0;i<31;i++){uint32_t b=vm_read32((r4+i)&~3u); nm[i]=(char)((b>>((3-((r4+i)&3))*8))&0xFF); if(!nm[i])break;} nm[31]=0; fprintf(stderr,"[SAVEDATA]   r4 dirName='%s'\n",nm); } }
        }
        /* YDKJ_NETOFFLINE: unresolved network NIDs (sys_net/cellHttp/cellSysutil)
         * default r3=0 (fake success) -> the game stores a NULL handle as an object
         * and later virtual-calls it -> the 0xC708C708 null-vtable crash. Return a
         * negative error instead so the game's online-content check takes its
         * graceful OFFLINE-FAILURE path and proceeds with the local Persistent.zip. */
        { static int _no=-1; if(_no<0)_no=getenv("YDKJ_NETOFFLINE")?1:0;
          if(_no){ switch(nid){
            case 0x139A9E9Bu: case 0x9FB6228Eu: case 0x05893E7Cu:
            case 0x52AAC4FAu: case 0x9638F766u: case 0x522180BCu:
              ctx->gpr[3] = 0x80010002u; /* generic failure (net unavailable) */
              return;
          } } }
        /* The generic fallback: distinct-once report, first-hit signature
         * dump, and PS3_HLE_UNRESOLVED (ok|fail) honored -- i.e. the function
         * below, which existed but was never called, so `=fail` was a no-op
         * and the first-40 cap above hid every import past the 40th unique
         * one (exactly what its comment says not to do). */
        ps3_hle_unresolved(nid, ctx);
        return;
    }
    g_last_hle_name = e->name;
    { static long s_ht = -1;
      if (s_ht < 0) { const char* ev = getenv("PS3_HLE_TOP"); s_ht = ev ? atol(ev) : 0;
                      if (s_ht < 0) s_ht = 0; }
      if (s_ht > 0) hle_top_note(nid, e->name, ctx, s_ht); }
    ps3_msf("hle:%s", e->name);
    { unsigned t = (unsigned)ctx->thread_id;
      if (t < PS3_HLE_INFLIGHT_MAX) g_hle_inflight[t] = e->name; }
    if (nid == 0xD0B1D189u /*cellGcmSetTile*/ || nid == 0xDC09357Eu /*SetDisplayBuffer*/) {
        static int _g=0; if (PS3_LOG_FIRST(_g, 8))
            fprintf(stderr, "[hle-trace] %s lr=0x%08X cia=0x%08X r3..r8=%08X %08X %08X %08X %08X %08X\n",
                    e->name, (uint32_t)ctx->lr, (uint32_t)ctx->cia,
                    (uint32_t)ctx->gpr[3],(uint32_t)ctx->gpr[4],(uint32_t)ctx->gpr[5],
                    (uint32_t)ctx->gpr[6],(uint32_t)ctx->gpr[7],(uint32_t)ctx->gpr[8]);
    }
    hle_generic fn = (hle_generic)e->handler;
    uint64_t r = fn(ctx->gpr[3], ctx->gpr[4], ctx->gpr[5], ctx->gpr[6],
                    ctx->gpr[7], ctx->gpr[8], ctx->gpr[9], ctx->gpr[10]);
    ctx->gpr[3] = r;   /* PPC return value */
    { unsigned t = (unsigned)ctx->thread_id;
      if (t < PS3_HLE_INFLIGHT_MAX) g_hle_inflight[t] = nullptr; }
    /* PS3_HLE_PTRCHECK: the guest stores HLE return values as guest pointers, so
     * an HLE returning a value outside guest RAM (>= 0x10000000) that is not a
     * CELL_ERROR code (0x8001xxxx / 0x8002xxxx) is leaking a truncated HOST
     * pointer. It surfaces much later as an unresolved indirect call with no hint
     * of where it came from, which is why it is worth checking for directly. */
    { static int _pl=-1; if(_pl<0)_pl=getenv("PS3_HLE_PTRCHECK")?1:0;
      if(_pl){ uint32_t rv=(uint32_t)r;
        if(rv>=0x10000000u && (rv & 0xFFFF0000u)!=0x80010000u && (rv & 0xFFFF0000u)!=0x80020000u){
          static int _n=0; if(PS3_LOG_FIRST(_n, 40)) fprintf(stderr,"[PTRLEAK] NID 0x%08X %s returned 0x%08X (out-of-guest-RAM host ptr?)\n",
            nid, e->name?e->name:"?", rv); } } }
}

/* Populated by the generated registration unit (gen_hle_nids.py). Weak so a
 * build without it still links (no HLE registered -> imports log + return 0). */
#if defined(_MSC_VER)
/* MSVC has no weak functions: /alternatename redirects references to the
 * default only while the strong definition from the generated unit is absent
 * -- weak semantics, and ignored when ppu_hle_nids.cpp is linked. */
extern "C" void ppu_hle_register_all_default(void) {}
extern "C" void ppu_hle_register_all(void);   /* generated unit; /alternatename falls back */
#  if defined(_M_IX86)
#    pragma comment(linker, "/alternatename:_ppu_hle_register_all=_ppu_hle_register_all_default")
#  else
#    pragma comment(linker, "/alternatename:ppu_hle_register_all=ppu_hle_register_all_default")
#  endif
#else
extern "C" void ppu_hle_register_all(void) __attribute__((weak));
extern "C" void ppu_hle_register_all(void) {}
#endif

extern "C" void ppu_hle_init(void)
{
    ppu_hle_register_all();

    /* The generated registration unit is per-game and easy to leave out: the
     * weak stub above means a build without it links and starts, then fails
     * later and somewhere else. Say so here, once, at the point where it is
     * still obvious what to do about it. */
    if (ps3_hle_count() == 0) {
        fprintf(stderr,
            "\n[ps3] WARNING: no HLE handlers are registered.\n"
            "  ppu_hle_register_all() is the weak do-nothing stub, so every firmware\n"
            "  import will return 0 and the first indirect call through one lands on\n"
            "  the import stub's own instruction word (a bare address like 0x39800000\n"
            "  is `li r12,0`, not a function).\n"
            "  Generate the table and add it to the build:\n"
            "      python tools/gen_hle_nids.py --all --out src/gen/ppu_hle_nids.cpp\n"
            "  See docs/GETTING_STARTED.md.\n\n");
        fflush(stderr);
    }
}
