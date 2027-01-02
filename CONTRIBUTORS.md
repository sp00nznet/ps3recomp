# Contributors

ps3recomp exists because people who love the PS3 keep showing up. Thank you to
everyone who has contributed code, fixes, testing, or a hard-won debugging
insight. This file is the canonical record of who did what; the README changelog
tells the story version-by-version, but credit lives here.

If you've contributed and aren't listed (or a line is wrong), open a PR against
this file — we want every name right.

---

## Maintainer

### Ned Heller — [@sp00nznet](https://github.com/sp00nznet)
Project creator and maintainer. Core toolchain (PPU/SPU disassemblers and
lifters, ELF/SELF/PRX parsing, NID system, runtime libraries and system-call
layer), the recompilation pipeline, and the batch-triage harness.

---

## Contributors

### Caner Saka — [@canersaka](https://github.com/canersaka)
Found and fixed a remarkable run of correctness bugs while stress-testing the
toolkit against a 22 MB / ~45,000-function **Yakuza: Dead Souls** port — which
turned out to be an excellent fuzzer for everything the pipeline got subtly
wrong. Landed in **v0.6.1 "Many Hands"**:

*Decode & lift correctness*
- **NID computation fix** — the suffix constant was truncated/corrupted and the
  digest was read big-endian; corrected to the authoritative 16-byte suffix +
  little-endian. Took NID resolution on a real game from 0/354 to 343/354.
- **VMX/AltiVec decode tables** — cross-referenced against the Power ISA manuals;
  fixed dozens of mnemonics mapped to the wrong opcodes that were decoding
  silently and lifting to valid C for the *wrong* operation.
- **VMX lifter handlers** — `addc`/`subfc` with carry-out into XER[CA], the
  unaligned vector loads `lvlx`/`lvrx`/`lvlxl`, `ldbrx`, `vsrw`, `vsububs`,
  `vsum2sws`, `vupkhsh`, `vrfim`, and a missing `vand` dispatch entry.
- **`sradi` decode for shifts ≥ 32** — the 6-bit shift's top bit lives in
  instruction bit 30, so the XO field reads 827 for shifts of 32+.
- **Function detection seeded from the `.opd` table** — seeds starts from every
  address-taken function descriptor (located by shape, since section names are
  often stripped), bounds them at the first `blr`, and filters phantom branch
  targets. A large improvement to coverage of pointer-only/virtual functions.

*Lifter throughput*
- **Parallel lifting** (`--jobs N`) across a process pool, chunked C output, and
  record-form CR0 handling — turned a multi-hour single-core lift into minutes.

*Runtime & libraries*
- **`sys_vm` syscall family (300–313)** implemented from scratch.
- **`sys_memory`** allocations from a committed-on-demand window matching
  real-hardware addresses, plus thread-safe bump allocation.
- **`sys_lwmutex_destroy`** lv2-correct ESRCH/EBUSY semantics + slot locking.
- **TTY syscall numbers** corrected to 402/403.
- **`cellVideoOut`** big-endian guest structs + corrected `CellGcmContextData`
  layout.

*Build & tooling*
- Excluded runtime test harnesses from the library build (clean MSVC build).
- **`tools/show_func.py`** — dump a single lifted function's C and/or its
  original PowerPC disassembly from the chunked output.

*Also incorporated (**v0.6.4** "Carry the One")* — the PPU **XER[CA] carry/borrow
bug class** (shift-algebraic `sraw`/`srad` forms + `mtcrf` mask, #21;
`subfe`/`subfme`/`addme`, #26), `cntlzw(0) = 32` (#35), the **PPU lifter
conformance suite** (#37), and the `vcmpgt*` handlers (#39); the SPU
**computed-`bi $r0` tail-jump classifier** (#36), self-referential branch
mislift fix (#30), full SPU ISA coverage (#31), byte-correct quadword helpers
(#32), `il` double sign-extension (#33), and preferred-slot link register +
`rchcnt` (#34); plus `mftb`/`mftbu` reading a real timebase (#38).

*Also incorporated (**v0.6.5**)* — cellFs big-endian out-params + `CellFsStat`
PS3 packing (#22), cellGame title id read from `PARAM.SFO` (#24), `sys_rwlock`
`EDEADLK`/`EPERM` lv2 semantics (#25), the `crnor`/`crnand` opcode-33/225
disassembler fix (#40), and **static firmware LLE** (`tools/lift_prx.py`) —
relocating a decrypted PRX to lift a real firmware module (e.g. the libsre
SPURS kernel) instead of HLE-ing it, under a bring-your-own-firmware model
that ships nothing derived from firmware (#53).

*Also incorporated (**v0.6.6** "Two Ports, One Toolkit")* — `fsqrt`/`fsqrts`
source-register decode + `vspltis` signed-immediate printing (#46), the
`addeo`/`subfeo`/`mulhwo`/`mulhwuo` overflow forms + `vupklsb`/`vupkhsb`/`vupklsh`
unpacks (#52), sub-millisecond `sys_timer` usleep (#44), `cellNetCtl` big-endian
out-params (#45), and `cellAudio` period-event delivery to notify queues (#54).

*Also incorporated (**v0.6.7** "Fine Print")* — NV40 VP/FP shader-decompiler
hardening (#47), `spu_disasm` channel-width/hbr/`bisl`-link/`ri7` fixes (#49),
sub-millisecond timeouts for event-flags/semaphores/mutexes (#50), corrected HLE
ABI signatures across cellPamf/Sail/Http/Ssl/Net/sysNet/sceNpTrophy/cellGameData
(#55), and a lifter/HLE audit toolkit + lv2 sync stress test (#56).

*Also incorporated (unreleased)* — a PPU/SPU correctness batch, several of which
were silent-miscompile classes rather than crashes:
- **VMX element-wise ops read big-endian lanes** — values were byte-reversed on
  x86, so every float lane op quietly computed on the wrong data (#74).
- **D-form loads/stores treat `rA=0` as a literal zero base**, not `GPR[0]` (#72).
- **Update forms write back `rA`** — indexed stores (#71) and FP loads/stores
  (#73); dropping the write-back leaves `rA` stale and corrupts every subsequent
  `(rA)`-relative access.
- **`lmw`/`stmw`** load/store multiple word (#68), **`mulldo`** overflow form
  (#70), and **`stvlx`/`stvrx`/`stvlxl`/`stvrxl`** Cell unaligned vector stores
  (#61).
- **Value-verified CAS** for `lwarx`/`stwcx` and `ldarx`/`stdcx` (#62).
- **FP correctness batch** — `fcmpu` NaN ordering, `fcti` saturation, single
  rounding, `vctsxs`/`vctuxs` (#60); plus the objdump decoder audit that found 5
  missing VMX float ops.
- **SPU**: `brsl` target parse broken by the disasm link-register fix — every call
  lifted as a silent no-op (#58); `bisl`/`bisled` target register is the last
  operand; single-round `fma`/`fms`/`fnms`, `fesd`/`frds` from the left word slot,
  and `fi`/`frest`/`frsqest` base+step interpolation (#51).
- **lv2**: `sys_mutex_trylock` recursive fast path pairs the host critical section
  (#67); `sys_spu_thread_group_create` reads r5 as priority and the name from the
  attr struct (#66).

*Also incorporated (unreleased, folded via `integrate/fold-2026-08-14`)* — a
guest-ABI and lv2 batch:
- **Guest callbacks receive r3 through r10** — the dispatch hook only plumbed
  four arguments, so any guest callback taking more than four read stale
  registers (#86).
- **One authoritative lv2 semaphore count** — the count lived twice (in
  `sys_semaphore_info::value` and in the Win32 handle), so timeout/wake races
  could lose tokens or park a waiter while `value` was already positive. `value`
  under `value_lock` is now the only count, the handle is a wake channel, and
  overflow returns the lv2 `CELL_EBUSY` instead of `CELL_EINVAL` (#88).
- **`cellFsReaddir` writes the real 258-byte dirent ABI** + a corrected CellOS
  generic error-code table (#85).
- **`cellGame` firmware parameter IDs, error values and buffer bounds** matched
  to the SDK (#84).
- **SPU `sync`/`dsync`/`syncc` emit real host memory fences**, with the `sync` C
  bit decoded instead of folded into plain `sync` (#87).
- **`cellAudio` clears each consumed ring-buffer block**, so an underrun replays
  silence rather than the previous block (#83).
- Plus the **`sync_stress` lv2 target wired into the build**, so the semaphore
  behaviour above stays executable outside a generated title (#88).

*The live RSX draw engine (**v0.10.0** "Three Platforms")* — a second, independent
draw engine beside the one [@sagemono](https://github.com/sagemono) built, brought
upstream from the [Yakuza: Dead Souls EX](https://github.com/canersaka/Yakuza-Dead-Souls-EX)
port (#113). It executes the guest's NV4097 command stream **as it arrives**
rather than replaying a recorded frame. `rsx_live_draw.c`, `rsx_dispatch.*`,
`rsx_vertex_compact.*`, `rsx_restart_cuts.h` and the vertex/fragment-program
decompiler updates are his work; it is opt-in behind `RSX_LIVE_DRAW`, so the
existing backend path is untouched when it is off. A second title driving the
same engine then needed the FIFO subchannel treated as a binding slot rather
than an engine selector, HDR (`F_W16Z16Y16X16`) colour surfaces, and
fragment-output NaN guards — all on top of his engine, not in place of it.


*The 2026-09 batch (#152-#161), from getting Yakuza: Dead Souls running on a Mac*
- **Lifted SPU threads** — a thread runs its own lifted image in its own
  architectural context, with lv2 copy semantics for the four thread arguments
  (games reuse one guest args block across a group and rewrite it between calls,
  so reading it lazily hands every thread the previous thread's values) (#152).
- **lv2 condition signals retained; static guest mutexes registered** (#153).
- **cellAudio** — guest ring indices wrapped, block tags and timestamps
  provided (#154).
- **cellSysutil** — dialog completions delivered from the guest callback poll
  (#155).
- **sceNpTrophy** first-use slots and registration completion (#156);
  **cellGame** content-volume space and guest paths (#157); **cellSaveData**
  callback ABI and guest file-request execution (#158).
- **RSX: full FIFO driver methods, serialized callbacks and MRT exports** (#159).
- **macOS native host, Metal rendering and game runner** (#160) — the second
  platform backend, and the reason aarch64 is proven rather than assumed.
- **sceNp** local score service initialized while offline (#161).

### Jonathan Del Corpo — [@JonathanDC64](https://github.com/JonathanDC64)
Correctness and robustness fixes distilled from a **Demon's Souls** port that
stress-tested the toolkit against a ~106k-function title. The title-agnostic wins
incorporated (**v0.6.6**):
- **SPU cross-function tail calls forced with `musttail`** — a guest loop whose
  back-edge crosses a lifted-function boundary was nesting one host C frame per
  iteration and silently overflowing the stack (a stack-overflow SE runs no
  unhandled filter, so the process died with no crash log and exit code 0); now an
  O(1)-stack jump under clang, with a call+return fallback elsewhere.
- **Mid-function / gap lifting sliced O(n²)→O(span)** — turned a ~40-minute
  no-output hang on 96k+ function titles into bounded work.
- **`sys_event_queue_receive` returns the event in r4–r7** (lv2 ABI) — callers
  that read the registers instead of the `sys_event_t*` buffer saw stale values.
- **`sys_memory_get_page_attribute`** renumbered 358→351 (0x15F) and implemented.
- **`CellFsStat` runtime-side layout** corrected to the 52-byte / 4-byte-aligned
  ABI, fixing the `ppu_fs.cpp` / `sys_fs.c` stat writers the v0.6.5 libs-side fix
  didn't cover.

Further title-agnostic fixes incorporated (**v0.6.7**):
- **`g_active_ctx` restored after guest callbacks** — it was left pointing at a
  stack-local scratch ctx, so after any callback the current-thread ctx pointer
  dangled and corrupted the crash handler / diagnostics; applied to both
  `ppu_guest_call` and `ppu_guest_call_ct`.
- **SPU `stop` signal code preserved** to a new `ctx->stop_code` — SPURS leaf
  tasks invoke kernel syscalls via `stop <code>` (EXIT/YIELD/WAIT/POLL/…), which
  the lifter was discarding.
- **`cellGameDataCheckCreate2`** (NID `0xC9645C41`) implemented — marshals
  StatGet/StatSet and fires the guest `funcStat` callback.

*(The port's remaining fork-specific work — SPU/PPU jump-table discovery tuned to
a different lifter architecture, and cellKb/Mouse/Rtc guest-pointer translation
that needs a big-endian rewrite — is tracked for a follow-up with a re-lift/test
loop rather than a blind port.)*

**v0.22.0**: a guest `longjmp` lands in the frame of its `setjmp`. The lifter
finds the SDK's pair by its first instructions and runs a host `setjmp` beside
each guest one, so a script error the game catches on a PS3 is caught here too.
Taken from their fork with its test. Their SPURS LFQueue trace also settled the
queue's any-to-any initial state.

### sagemono — [@sagemono](https://github.com/sagemono)
Real-controller correctness surfaced by a DualShock-as-XInput bring-up
(**v0.6.5**):
- **cellPad DIGITAL2 packing** — `hs->buttons` carries DIGITAL1 in its low byte
  and DIGITAL2 (the face buttons cross/circle/triangle/square + L1/L2/R1/R2) in
  the high byte; the whole value was being written into DIGITAL1 with DIGITAL2
  forced to 0, so every face button was dead. Split correctly (#42).
- **analog-Y centering** — reflect the inverted Y about 128 (`256 - x`) instead
  of `255 - x`, which turned a centered stick into 127 (`0x7F`, aliasing
  SELECT+START self-exit + TRIANGLE).

The **RSX draw engine** and the toolchain work behind it, developed across a
homebrew TUI (cellmark), vkcube, wave, and a PSL1GHT/Tiny3D bring-up
(*unreleased*):

*Rendering*
- **2D/dbgfont pipeline + vertex-program capture**, then **executing the title's
  real NV4097 vertex program** on D3D12 for pixel-perfect text (#43) — grown from
  there into guest fragment-program pipelines, per-draw textures and VP constants,
  indexed draws, render-to-texture, MRT, multi-unit textures, FP predication and
  branches, float RTs, and a VS cache keyed by ucode hash.
- **Present correctness** — present only on guest flip (partial-frame flicker),
  present at the clear boundary (ring-wrap blink), flips ordered against the
  drain, honest flip status, synced non-blocking flips.
- **FIFO ring recycle on wrap** — the command ring never recycled (the callback
  OPD was null), wedging ~200 frames in; a real command-buffer-full callback now
  drains and resets it.
- **`cellGcmSetFlipCommand` context argument**, `MapMainMemory` never handing out
  IO offset 0 (FIFO collision), back-end label byte-swap, and discrete-GPU
  selection by default.

*Lifter & toolchain*
- **`blrl` dispatched as an indirect call** — it was lumped with `blr` and emitted
  a bare `return;`, dropping the call *and* skipping the frame epilogue, so `r1`
  leaked the frame size on every function-descriptor call (#42).
- **EBOOT (`ET_EXEC`) import parsing** — the lib-stub table was only reachable via
  the PRX module_info path, so every retail main executable reported 0 imports;
  now located via `PT_PROC_PRX_PARAM`. Minecraft: 0 → 345 NIDs across 30 modules
  (#41).
- **`lift_function` indexed by address** — an O(refs·N) mid-function pass hung the
  lifter indefinitely after "100% lifted" on large titles (~11.6k refs × 3M
  instructions); now bisect over a cached sorted index (#41).
- **Rotate-by-0 undefined behaviour** in the rotate helpers — `v >> (64 - n)` at
  n=0 is UB, and clang miscompiled the `clrldi` truncation idiom that every 32-bit
  address/index cast lowers to (#41).
- **Function-registry sizing** for >64k-function titles, jump-table switches as
  in-function computed gotos, multi-TOC jump-table discovery, and callee-save
  detection that rejects a reused save slot / scratch spill.
- **Lifter torture suite** — 3793 KATs against an independent PPC model (#64),
  plus the fused-fmadd / PPC NaN / `mfspr`/`mtspr` semantics it surfaced.
- **`sys_spu_image_import`** implemented (SPU ELF → entry point + segment table)
  and the SPU image syscall numbers corrected (#57).

A **guest-ABI HLE correctness batch**, mostly surfaced by LBP and DeferredShading
bring-ups (folded via `integrate/fold-2026-07-24`):
- **Guest-EA / big-endian out-param marshalling** across the HLE surface — a run
  of handlers were writing host pointers or native-endian values into what are
  actually guest VM addresses: `cellUserInfo` (overflow), trophy u64s,
  `cellGameGetParamInt` DISC type, open PSID, `cellRtc`, save-data user paths,
  `cellJpgDecDecodeData`, `cellPngDec` (first live use, DeferredShading), and the
  `cellAudio` read index as a BE u64.
- **`cellFsSdataOpen` with real SDATA/EDAT (NPD) decryption**, `cellFsMkdir` + the
  game-data dir created where the VFS actually looks, and a `/dev_hdd0` overlay
  onto the installed-update tree (`PS3_HDD0_ROOT`).
- **Honest state, not silently-faked CELL_OK** — a module name that matches no
  file now fails; net reports a real offline state with real SDK NP error codes;
  `sys_time_get_system_time` returns real microseconds instead of a call counter.
- **Raw-`sys_fs` path parity** — strip mount prefixes so raw `sys_fs` opens hit
  the same host tree as the cellFs layer; `cellHttpCreateClient` guest-EA
  translation (fixed a boot crash); HLSL-safe NaN/Inf fragment-program constants;
  `sys_spu_image_import` segment source EA at the correct offset.

The **SPU-lifter "faithful adoption"** (branch `spu/faithful-adopt-caner`, folded
via `integrate/faithful-adopt-caner`) — a from-scratch re-implementation of the
SPU decode/lift + runtime, consolidating the interpreter and function registry
into `spu_channels.c`, plus LBP SPU/SPURS bring-up and RSX texture support
(G8B8/DXT, deswizzle). **This work re-adopts the original SPU decoder/lifter and
runtime that [@sp00nznet](https://github.com/sp00nznet) and
[@canersaka](https://github.com/canersaka) authored** — their commit history for
that work stands on its own (the `caner/ppu-*`, `c6*/c7*`, and the core SPU
subsystem commits); the faithful-adoption branch is a parallel re-derivation, and
credit for the underlying design belongs to them.


*The 2026-09 cellGame batch, from LittleBigPlanet*
- **cellGame content root** — the host directory `/dev_hdd0/game` maps to has to
  be the same one `ppu_fs.cpp` resolves that mount to. When the two disagreed,
  a title wrote its game data into one directory and read it back from another,
  found nothing, and reported the data as **corrupt** rather than missing (#163).
- **`cellGameContentErrorDialog`** implemented (#162), and the per-build LBP SPU
  sources made optional (#164).

This batch also surfaced a gap nobody could have found alone: with it, **Twisted
Metal reaches `cellGameCreateGameData` for the first time**, and that path calls
`cellGameSetParamString`, which nothing implemented. Exactly the kind of thing a
port owner cannot see from inside their own title.

*The 2026-09-10 SPU lifter and EDAT batch*
- **`bi $rN` classified by basic block, not by function** — `compute_link_returns`
  bounded both backward scans by the enclosing lifted *function*, but the lifter
  splits long straight-line runs into several functions that chain by
  fallthrough, and a split is not a control-flow edge. A scan that stops there
  stops mid-block, having seen only part of it, which defeats the predecessor
  refinement the function already does (#169).
- **`hbra`/`hbrr` decoded as the 7-bit opcodes they are** — only `hbr` is the
  11-bit RR form; testing the other two against a 9-bit field can never match, so
  a stub carrying a branch hint decoded to UNKNOWN and the SPU fell into
  branch-to-0. Found independently of the identical fix already in the tree,
  from a different witness (#166).
- **`--extra-funcs` passthrough** in `build_spu_workloads` (#165) and
  `lift_jobmods` (#170). An SPU address reached only by an indirect branch is
  invisible to `--auto-functions`; an image entered by an *interrupt vector* has
  no branch path from its entry point at all. The job modules need it most —
  they all stream into the same LS 0x4000 buffer with one resident at a time, so
  a BRANCH-TO-0 names an address with no module attached to it.
- **EDAT license types 1 and 2, and the 0x08/0x10/0x20 flags** — `edat.c` handled
  only self-keyed SDATs and license-type-3 "free" EDATs with one of four public
  klicensees, refusing everything else up front. Adds the missing HMAC-SHA1 hash
  modes 0x01 and 0x04 alongside the AES-CMAC mode 0x02 that was there (#167).
- **List-DMA issue tracing** — a list DMA takes its own path through the MFC and
  never reaches `mfc_do_transfer`, so the always-on per-transfer trace never saw
  one. Two lines that turn a run where everything downstream depends on a single
  invisible list command into something you can read: the destination LSA at
  issue, and what a stall handler leaves behind (#168).

*The 2026-09-16 WWS job-manager batch, from LittleBigPlanet*
- **`bi $rN` through a non-r0 link register returns through that register**
  (#174) — Sony's compiler links through r4/r5/r6/r8/r78 as well as r0, and
  `SPU_RET` always took r0, so every such return unwound the host stack and the
  job manager restarted on every job.
- **`lift_jobmods` seeds the entries modules reach only through data** (#175) —
  the post-header stub and the hand-built return addresses that 46 of 47 job
  modules use.
- **SPU drain resumes at a lifted entry and unwinds an `iret` to the frame that
  took the interrupt** (#176).
- **The taskset syscall HLE'd for a standalone task on a planted context**
  (#177) — LBP's audio tasks died on their first syscall and the loader waited
  forever on their event flag.
- **`_sys_spu_image_import` writes the segment source at +0x10** (#178) — the
  FMOD mixer DMA'd its DSP overlay from EA 0 and jumped into zeroed local store.

### Paulo Adriano Alves — [@pauloadrianoalves](https://github.com/pauloadrianoalves)
Initial **PPU boot path** and supporting tooling (PR #3, partially incorporated
in **v0.6.2** — the SPU portions were superseded by the v0.6.0 SPU subsystem and
not taken):
- **PPU boot scaffold** — `runtime/ppu/` (loader, HLE dispatch, sysprx, fs) +
  `runtime/host/host_main.c`: the per-game path that loads a lifted PPU image,
  links it with the HLE runtime, and boots it. Compiled per-game against the
  lifter-generated `ppu_recomp.h`, so it lives outside the game-agnostic runtime
  library build.
- **RSX shader decompilers** — `libs/video/rsx_fp_decompiler.*` and
  `rsx_vp_decompiler.*`: NV40 fragment/vertex program → host shader translation,
  with a validation-test corpus.
- **Tooling** — `tools/ppu_loader.py` (image manifest / OPD table / TOC / imports
  extraction) and `tools/gen_hle_nids.py`.
- **Docs** — `docs/PPU_RECOMP.md`, `docs/RSX_FRAGMENT_PROGRAM.md`.

### gnome41 — [@gnome41](https://github.com/gnome41)
While porting *DBZ Budokai HD*, [gnome41's fork](https://github.com/gnome41/ps3recomp-dbz-budokai-hd)
surfaced and fixed real bugs in the shared SDK that have been incorporated
upstream:
- the AltiVec VX-form **11-bit XO extraction** fix (~3,800 instructions were
  mis-decoded);
- **19 additional VMX integer lifter handlers** + `crorc` / `crandc`;
- **SPU decoder corrections** (RI16 branch forms, channel opcodes per the IBM
  Cell BE manual);
- a `find_functions.py` walrus-syntax fix.

### Lucas Picoli — [@LucasPicoli](https://github.com/LucasPicoli)
- **Linux/GCC build fixes** — glibc's `st_atime`/`st_mtime`/`st_ctime` macros
  were shadowing identically named `CellFsStat` / `CellSaveData` members; five
  translation units now compile clean so downstream game projects get a Linux
  runtime to link against. (v0.6.1)

### slushiimusic — [@slushiimusic](https://github.com/slushiimusic)
Gave the project its first CI and its second platform, in **v0.9.0**.
- **macOS is not actually supported, and said so with receipts** (#94) — the
  docs advertised Apple Clang 14+ under "full support" while the runtime failed
  to compile on arm64 with 77 errors. Filed with the errors *and* a fix.
- **arm64 macOS build + the first CI this repository has ever had** (#95).
  Its value was immediate and slightly embarrassing: it failed 17 seconds after
  landing on a `getenv` without `<stdlib.h>` that MSVC had been quietly
  accepting, and again on Win32 timing APIs used unguarded.
- **RSX → Metal backend, POSIX host, and the draw path** (#96) — a second
  graphics backend beside D3D12: clear, flip, guest vertex fetch, a
  pipeline-state cache and blend translation, windowed or headless.
  `runtime/host/host_posix.c` drives cellGcm → RSX → backend with **no lifted
  game**, hand-building a big-endian NV4097 command buffer — which is what
  makes non-Windows graphics work startable at all.
- The CI those PRs brought asserts the **presented pixel** rather than an exit
  code, and running the existing lifter suites under it immediately exposed
  fifteen silent VMX miscompiles that had been in the tree unnoticed.

### lilbeefaroni — [@lilbeefaroni](https://github.com/lilbeefaroni)
- **Caught the porting guide documenting flags that do not exist** (#93) —
  `elf_parser.py --output` / `--decrypt`. Both were wrong, and auditing every
  documented command against its tool's real argument parser turned up four more
  in the guide and two in the README. Fixed.

### tomspilman — [@tomspilman](https://github.com/tomspilman)
- **Found `spu_lifter.py --header-name` silently ignored** (#181) — the flag set
  the output filename but the emitted `#include` stayed hardcoded to
  `spu_recomp.h`, so any image lifted under a custom header name produced a
  source file that could not compile. Every in-tree caller happens to pass the
  default, which is exactly why it survived: a flag that only breaks for the
  second person to use it.

### Filedownloader-tech — [@Filedownloader-tech](https://github.com/Filedownloader-tech)
- **Build failure report with a full log** (#89) — the kind of report that can
  actually be acted on.

### gabryboy12-ai — [@gabryboy12-ai](https://github.com/gabryboy12-ai)
- **Put Linux and macOS back on the build** (#191) — three recent commits had
  reached for Win32 API that GCC/Clang builds do not have (a bare
  `__declspec(thread)`, `LONG`/`InterlockedExchange`/`Sleep` outside `_WIN32`,
  and `GetFileAttributesA` in two diagnostic gates), so master stopped building
  off Windows. Fixed each the way the file already did it, and gave the compat
  layer a POSIX `GetFileAttributesA` with a test.
- **A Vulkan RSX backend** (#182, #192) — Linux had no renderer. Opt-in,
  `libvulkan` loaded at run time, Vulkan 1.0 core only: clears, the fixed-function
  fallback path, depth, textures and an SDL2 window first, then the guest's own
  vertex/fragment programs through an HLSL → SPIR-V translator on the shared
  register-file draw engine. Every `ps3recomp_host` scene passes on it under
  the Khronos validation layer — on lavapipe in CI, and on a Nintendo Switch's
  Tegra X1.
- **Vulkan stencil** (#231): the depth format now carries stencil
  (`D32_SFLOAT_S8_UINT` first), so the engine's stencil state takes effect.
  Verified with a two-pass stencil scene on lavapipe and on the Switch.

### André Brum — [@andrebrumdev](https://github.com/andrebrumdev)
Lifter and RSX correctness found bringing up *God of War II HD* and *Ben 10
Omniverse* — every fix arrives with a test that fails on master.
- **Jump-table base register arbitrated by validated targets** (#179, fixing his
  own report #115) — with `lwzx rD,rA,rB` either operand can be the table base;
  the lifter took the first one it could resolve, so an absolute table whose
  index also came off r2 lost its dispatcher silently.
- **Callee-save slots snapshotted only for a real epilogue restore** (#207) — a
  reload of a frame local written by `stvx` or through a pointer read the stale
  value from fragment entry; a Ben 10 dialog band drew half a tile off-centre.
  Same PR: **`vcmpequb.`/`vcmpequh.` set CR6**, closing the last gap in the
  family.
- **`SET_TRANSFORM_CONSTANT` is a 32-dword window, not 64** (#208) — three
  registers above it were landing in the vertex constant file, inside God of
  War's skinning palette: 46% of samples had a non-rigid bone, now 0.1%.
- **`-msse4.1` probed instead of assumed** (#206) — Apple clang 21 and aarch64
  GCC reject it outright.

### Kurtisone — [@Kurtisone](https://github.com/Kurtisone)
Draw-engine, Vulkan and SPURS fixes found bringing up *Twisted Metal* on
Linux/Vulkan. Each one comes with a measurement or a test, and most of v0.14.0
came from this work.
- **Surfaces read through guest memory in another format** (#236): a depth
  buffer read as colour, a Z16 shadow map, a float packed into RGBA8. Write
  serials let the engine pick the newer of the two surfaces at one address.
  Plus `RSX_ENGINE_PASS_DUMP` to find which pass of a frame first goes wrong
  (#237).
- NV3089 surface coherence (#224), display buffers and flips handed to the
  engine (#223), texel-addressed coordinates (#221), B8 (#220), Z16 far-plane
  clears (#235).
- Vulkan: RGBA16F targets (#222), cube maps (#229), images sized by the device
  limit (#227), cached readbacks (#245), and dumping every nth frame (#219).
- **An SPU-signalled SPURS task wakes at once** (#242). It used to wait out a
  1 s timeout, which made one frame of post-FX take 4.1 s.
- SPURS taskset fields kept out of guest memory (#240), barrier and
  `GetTasksetInfo` (#241), IO-table-first offsets (#238), a POSIX
  `ps3_ms_now` (#244), real POSIX lwmutex/lwcond (#225), safe stack scans
  (#217), SPU disassembler `orbi`/`xorhi`/`xorbi` (#239), `--chunk-lines`
  (#216), `PS3_NULL_READ_STACK` (#226) and `g_ppu_main_ctx` (#228).
- Depth bounds test in the draw engine and Vulkan (#319), measured on Twisted
  Metal's deferred lighting.
- **v0.16.0, 12 PRs.** In-stream flips that complete when the RSX reaches them
  (#343), get across a JUMP (#347), FP16 transfers (#367) and pixel-wise row
  conversion (#348); a cache of HLSL to SPIR-V translations (#346); Vulkan
  feedback snapshots (#352) and a split present (#351); atomic task signal
  bits (#340), job frames below cache buffers (#366), AVX2/SSE2 SPU float
  (#369, #370), and AIO reads that keep the fd's position (#376).
- **v0.18.0, 5 PRs.** `SPU_PCSAMPLE` is read once at init instead of on every
  DMA, with the regression test the competing fix lacked (#243). AVX2 estimate,
  interpolation and float/int conversion helpers, four lanes at a time (#500).
  In Vulkan, each draw gets its own vertices, indices, constants and descriptor
  set rather than sharing one set across the frame (#536). A cellPad port with
  no controller attached reports centred sticks instead of zero, which several
  titles read as a stick held hard left (#496). The twistedmetal regression run
  clears its FIOS file cache before starting, so a stale cache cannot make a
  run look green (#498).


### undecuple — [@undecuple](https://github.com/undecuple)
- **Real video decode in cellVdec** (#215): H.264 and MPEG-2 through FFmpeg,
  loaded at run time and never linked. Pictures come out in display order, with
  pic items, PICOUT and EndSeq flush, in YUV420/UYVY/ARGB/RGBA. The loader is
  reusable for cellAdec and cellDmux.
- A detailed set of about 60 general fixes from a *Killzone 3* port (#214),
  each with a focused test against v0.13.0.
- **v0.15.0, 33 PRs from the Killzone 2/3 ports.** In the lifter: VMX lane
  order (#269), `lwax` jump tables (#285), `sc` fall-through (#297), carry-form
  callee-save reloads (#320), and `--chunks` (#254). In the loader: TLS sizing
  (#253), a per-coroutine call-depth guard (#270), and MinGW thread-locals
  (#271). In cellGcm: IO table and leak (#255), `GET_REPORT` DMA context
  (#256), user commands (#273), and in-FIFO flip (#275). Depth export,
  depth-as-texture, Z16 clears, MSAA, predicated selects and sampler keys
  (#278-#282, #321). cellFs (#257, #258), PSF saves (#322), UserAutoSave
  (#276), cellHttp (#260, #261), NP (#259, #323), EDAT klicensee (#274),
  lwcond layout (#277), cellFont (#324), SPURS argument ABI (#309, #310), SMC
  `lqa`/`stqa` (#268), and the MFC table (#272).
- **v0.18.0, 11 PRs.** The published error-code bases move: GCM to
  `0x80210000` and SPURS task codes onto their own `0x80410900` (#414) — the
  one change in the batch a downstream port can see in a literal value. A
  thread that has exited is gone and its id is not handed straight back out
  (#415). The licence area answers as system parameter `0x0122` (#429).
  cellVdec never returns handle 0 (#495). XInput is loaded at run time instead
  of being imported, which also takes `xinput` off the Windows link line
  (#494). stdout and stderr are buffered with a timed flush, and nothing is
  lost at exit, on `abort()` or through the unhandled-exception filter (#524).
  Five docs PRs: `SPU_LIFTER.md` (#425), the SPU workflow in `GETTING_STARTED`
  and the porting guide (#426), prerequisites reconciled across five documents
  (#427), template paths matched to the CMake (#428), and `CITATION.cff`
  (#535).
- **v0.19.0, 10 PRs.** The FIFO walker decodes the new-style JUMP (#675),
  and the tile and zcull call lines print only in verbose mode (#676).
  Fragment programs honour the per-source input precision modifiers (#670).
  Both D3D12 renderers pick the high-performance adapter, with a WARP
  fallback (#669). cellAdec decodes AC3 through the run-time FFmpeg loader
  (#671). sceNpSignaling gives connections for Matching2 room members, with
  context ids from 1 and `ActivateConnection` (#690), and cellSysutilAvc2
  exports Load, Unload and the setters (#689). `vmaddfp`/`vnmsubfp` without a
  libm call per lane (#674). MinGW: header-defined shared data with
  `selectany`, and `timespec_get` on msvcrt (#668). `sync_stress` takes tick
  differences modulo 2^32, so it passes after 24.8 days of uptime (#627).
- **v0.20.0, 3 PRs.** Each PPU reservation context is registered once (#758);
  the D3D12 GPU waits give up only on a removed device (#764); and
  `cellGcmGetLastFlipTime` returns the system time of the last completed flip
  (#783).
- **v0.21.0, 1 PR.** `ps3_fma.h`: MinGW builds without hardware FMA get a
  correctly rounded fused multiply-add for PPU `fmadd` and the SPU double
  fused ops; every other toolchain keeps the platform `fma()` (#687).
- **v0.22.0, 4 PRs.** Their open-net client, which began as `sp00nznet/psnr`
  and has gone well past it, is the network layer now: bounded buffers and
  timeouts, relayed datagrams accepted only from the server, and rooms of more
  than eight players (#965). `cellHttp` answers the request-header and
  cookie-init calls, and headers that outgrow the 4 KB request are dropped
  instead of written past it (#903). `INLINE_ARRAY` vertices ignore an earlier
  draw's frequency divider and base index (#904). An SPU function that runs off
  the end of its lifted range goes on at the next address instead of looping,
  with a warning at lift time (#936).

### robbe1912 — [@robbe1912](https://github.com/robbe1912)
- **D3D12 fragment-program source capacity** (#230): a 256-instruction program
  produced 57 KB of HLSL against a 32 KB buffer and was dropped as a decompile
  failure. Comes with a synthetic regression fixture.
- **v0.21.0, 2 PRs.** The window-title FPS counts presented frames, not
  renderer batches (#900). `SPURS_LANES=1..6` overrides the worker count of
  multi-lane SPURS instances (#901).

### tekulvw — [@tekulvw](https://github.com/tekulvw)
- **SPU interpreter `ILH`** (#234): it had shared `IL`'s case and repeated a
  32-bit immediate instead of a halfword. The test runs the real interpreter.
- **v0.15.0, 34 PRs: a correctness sweep of the runtime and the Metal
  backend**, each with a fixture that fails before the fix.
  - SPURS policy scheduling with per-instance workers and contention limits
    (#291), private per-context DMA and reservation state (#290), interpreter
    hand-off (#266), and SPU ELF discovery in the build (#288). Also SDCRZ
    (#295), FNMS (#318), the interrupt-enable bit (#289), and the SPURS
    task/taskset fixes (#283, #284, #298, #306).
  - argv/envp (#263) and HLE registration regeneration (#262).
  - RSX: depth compare (#302), sRGB output (#304), texture gamma (#305),
    colour-input clamp (#303), depth24 (#299), depth-export cache keys
    (#301), and immediate vertices (#292). Metal: depth readback (#300),
    colour snapshots (#307), clears (#293), window close (#308), and FPS
    diagnostics (#294).
  - cellFs directory entries and disc roots (#247, #249), GCM strict IO
    mapping (#248), network (#250, #265), timezone (#264), sysmodules (#267),
    dialogs (#251), and Sail (#252).
- Guest spinlocks with a 32-bit atomic on LP64 hosts, an arm64 fault
  (#326, v0.16.0).
- **v0.18.0, 45 PRs — the largest set in the release.** Three threads run
  through it.
  - **SPU dispatch and residency.** Streamed code regions are verified once
    per load and then dispatched by residency (#420); resident-code ownership
    is honoured when the interpreter rejoins lifted code (#419); a per-thread
    cache sits in front of `spu_lifted_lookup`, on by default (#481).
    Indirect-dispatch registry lookups (#436) and the per-thread MFC engine
    lookup (#421) are memoized, and an image's fingerprint is reused while its
    bytes are unchanged (#433). Lifter coverage verifies job-module regions
    and embedded SPU programs, reports dispatch misses loudly rather than
    silently, and handles spilled PPU jump tables (#444).
  - **Exact float and coherency.** NEON float ops without scalar fix-up lanes
    (#445), and opt-in `SPU_FLOAT_RZ` running single precision natively under
    a round-toward-zero FPCR (#479). `GETLLAR` without the lock-line lock for
    registered holders (#441), only the reserved lines of a PUT copied under
    it (#484), a brief spin before parking on the POSIX lock-line lock (#443),
    DMA event producers serialized against reservation-lost notifications
    (#418), and the parked-task scan bounded on every committed lock line
    (#450).
  - **Draw engine and Metal.** A larger surface is reused only on the same
    sample grid (#422), each texture key remembers where it was last found
    (#438), the per-draw pipeline key is cheaper (#459), index runs append in
    one pass (#465), and a draw's vertices are fetched attribute by attribute
    (#458). `rsx_state` is handed only the methods with outside effects when
    the draw engine is on (#466). The Metal staging arena records into a
    pooled `MTLBuffer` (#440) with one reused depth-readback buffer (#461).
  - Plus the diagnostics gates the release is named for: the GCM FIFO walker
    stops calling `getenv` per packet (#437), the guest load/store watch hooks
    go behind one inlined load (#483), the PUT poison scan runs only when it
    can be reported (#454), and `PS3_TPROF` (#480) and `RSX_WALKER_PROF`
    (#467) arrive as opt-in samplers.
- **v0.19.0, 13 PRs.** The executable's primary thread priority is
  honoured (#651), and completed callbacks are told apart from a missing
  dispatch (#652). Address-only overlay registries reject unrelated large
  GETs (#654). NEON `fi` and `cflts` on ARM64 (#677) and a four-lane SSE4.1
  form of the single-precision helpers (#683). Vulkan R32F and RGBA32F colour
  targets (#681), stale engine releases kept off live Vulkan objects (#682),
  and explicit current vertex colours preserved (#658). sceNp answers
  presence details and entitlement lists offline (#679), and Sail keeps its
  allocator argument (#653). The runtime exports its probed SSE4.1
  requirement to consumers (#678), macOS CI runs on `macos-15` (#680), and the
  cellVoice port functions cite their SDK references (#487).
- **v0.20.0, 40 PRs**, most of them opt-in and off by default.
  - **Fixes**: event queues are published only once initialised, and pushed
    under the table lock (#804); the HLE fast path writes the caller's TOC
    slot, which left r2 = 0 on a fresh stack and stopped a title booting
    (#805); a depth-0 SPU restart leaves no stale drain return point (#806);
    glibc's static-TLS overhead is added to `CreateThread` stack sizes (#720);
    the POSIX guest arena in the template is mapped 4 GB aligned, as `vm_init`
    does (#723). `cellFsUnlink` through the PPU HLE deletes the file (#661),
    and Sail keeps its Start and Stop call tokens (#663).
  - **Graphics**: immediate vertices render in the live D3D12 backend (#662);
    current-target feedback survives size aliases (#665); unbound Vulkan
    engine units read as transparent black (#754); a depth-bounds snapshot is
    re-taken into one texture, with a per-pass mode,
    `PS3RECOMP_ENG_DEPTH_BOUNDS=2` (#755); texture register decodes are reused
    across draws (#762); the Vulkan RSX backend builds on Windows (#746).
  - **Presenting and pacing**: one host present per executed flip
    (`PS3RECOMP_RSX_SINGLE_PRESENT=1`, #721), adaptive flip pacing
    (`PS3RECOMP_GCM_FLIP_PACING=adaptive`, #724), direct Vulkan engine
    presents (`PS3RECOMP_VK_DIRECT_PRESENT=1`, #738), and a present thread for
    Metal (`PS3RECOMP_RSX_PRESENT_THREAD=1`, #741) and Vulkan (#752), which
    keeps periodic frame dumps working (#818).
  - **Wake-ups instead of polling**: the FIFO walker on an SPU write of put
    (`PS3RECOMP_GCM_SPU_PUT_KICK=1`, with the template waiting on the kick,
    #816) or a PPU store of it (`PS3RECOMP_GCM_PPU_PUT_KICK=1`, #817); the
    SPURS coordinator on RSX releases to its request line
    (`PS3RECOMP_RSX_RELEASE_LINE_WAKE=1`, #729) or a store there
    (`PS3RECOMP_SPURS_STORE_WAKE=1`, #820); and per-worker SPURS wakes
    (`PS3RECOMP_SPURS_WORKER_WAKE=1`, #819).
  - **Cheaper bookkeeping**: live SPU holder counts
    (`PS3RECOMP_SPU_LIVE_HOLDERS=1`, #731), open-reservation counts on the
    PPU (`PS3RECOMP_PPU_RESV_OPEN_COUNT=1`, #732), a POSIX host thread pool
    for async SPU tasks (`PS3RECOMP_SPU_TASK_POOL=1`, #733), and a deadline
    yield for short `sys_timer_usleep` on POSIX
    (`PS3RECOMP_USLEEP_SPIN_US`, #725). A guest page write watch
    (`PS3RECOMP_VM_WRITE_WATCH=1`, #727) with preservation sessions (#728)
    lets host caches prove guest data unchanged.
  - **Diagnostics**: a Vulkan present-rate report (`PS3RECOMP_VK_FPS=1`,
    #736), a render-target churn counter (`PS3RECOMP_RSX_TARGET_CHURN=1`,
    #737), counts of the D3D12 vtable path's dropped draws and deferred flips
    (`D3D12_DROP_STATS_EVERY`, #747), a per-transfer SPU PUT watch on one guest
    word (`PS3RECOMP_SPU_PUT_WATCH`, #744), and interpreter, CTR64 and HLE TOC
    regression fixtures (#722). A native OSK lifecycle with a headless host
    (`PS3RECOMP_NATIVE_OSK`, #739).
  - **Port tooling**: `tools/check_public_tree.py`, a content guard that keeps
    game data and local paths out of a port's tree, and
    `tools/fetch_sdk_pins.py` for a pinned SDK (#726);
    `tools/ppu_function_splice.py`, which applies a lifter fix to an existing
    lift one verified function at a time (#730); `tools/lift_hooks.py`,
    pinned and round-trip-verified hooks in lifted sources (#743); and build
    extensions and lifecycle callbacks in the project template (#742).
- **v0.21.0, 2 PRs.** An opt-in macOS AppKit host for the native OSK, a sheet
  on the Metal game window (`PS3RECOMP_NATIVE_OSK_MACOS=ON`, #749). The Metal
  presenter no longer lets an occluded or minimised window pace the title;
  `PS3RECOMP_METAL_DRAWABLE_BOUND_MS` tunes or disables the guard (#808).
- **v0.22.0**: their guest `longjmp` proposal (#735) restores the runtime's
  indirect-call depth on a throw. The version that landed does too.
- **v0.23.0, 1 PR.** The Windows host for the native OSK (#750): a dialog owned by
  the game window, with a test that runs it on a desktop of its own. It is built by
  default, so a title on Windows gets text from the player for the first time.
  Their MFC lookup cache (#421) is on by default now as well.

### Noah Peterson — [@NoahBPeterson](https://github.com/NoahBPeterson)
Runs the *inFAMOUS* port.
- **Hardware-exact SPU float semantics** (#287): extended range, truncation,
  denormal flush, `frest`'s table, and an exact-arithmetic referee. NEON paths
  are bit-identical and 1.6-4x faster. Replaces the old GPL-derived float code.
- **Exact VMX and branch decode in the PPU lifter** (#286): about 45 VMX ops
  that were no-ops, VSCR/CR6, BO/BI decoding, and 64-bit CTR.
- Both are pieces of the LLE firmware and conformance work in #213.
- **First to propose** (in #213, opened 7 Oct 2026) several changes that later
  landed from other PRs without crediting him: the lifter's source-chunk size
  option and the POSIX-safe stack scan (#216, #217), real lwmutex/lwcond locking
  on POSIX (#225), and the VMX ops, `spu_disasm.py` immediates, SMC `lqa`/`stqa`
  fix and MFC table that #214 lists as overlapping. Credit for those is shared
  with him.

### erikomis — [@erikomis](https://github.com/erikomis)
Fixes found bringing up *inFAMOUS 2* on the inFamous branch, sent to master as
well:
- jump tables behind a tail-call epilogue (#311);
- a parked FIFO given time to be patched (#312);
- the `SPU_RdDec` 231 s wrap (#313);
- NV40 pack/unpack opcodes (#314);
- cellGem/cellCamera imports (#315);
- Metal command-buffer errors reported (#316).
- **v0.16.0, 21 PRs.** 3D textures (#335); FACING/TC8/TC9 (#328),
  perspective-correct texcoords (#329), `_bx2` and biased-remap fetches (#331),
  Y16_X16/HILO8 crossbars (#332); flips that complete in order (#354), a
  bounded semaphore acquire (#327), GCM callbacks at timer sleeps (#353),
  unscaled NV3089 rows (#334); Metal MRT masks (#330), anisotropy (#373),
  FXAA and sharpening (#374), gamma (#355) and `precise::` math (#356);
  sparse texture re-hashing (#375) and per-draw vertex spans (#357);
  `PS3_FTRACE` (#339), FP debug knobs (#336), `PS3_LANG` (#333),
  `PS3_GAMEDATA_ROOT` (#338) and full-strength rumble (#372).
- **v0.18.0, 41 PRs**, and the macOS and Linux bring-up work is the spine of
  it.
  - **Raw SPUs run on POSIX** (#473) — each with its own program, `SPU_RunCntl
    = 0` stopping a running one (#505), and raw-SPU images carrying a
    parameter area the loader fills in (#538).
  - **One window across an `exitspawn`** on macOS, via `tools/host_window` and
    a Metal host-surface mode over shared IOSurfaces (#509), with the guest
    moved off the main thread (#477) and the whole 32-bit guest space backed
    on POSIX as it already was on Windows (#475). One host clock backs `mftb`,
    system time and timers, through `mach_absolute_time` (#540).
  - **SSE4.1 and AVX2 forms of the per-lane integer and quadword helpers**
    (#512) — about 72 helpers, including a rewrite of `cbd`/`chd`/`cwd`/`cdd`
    that drops their 16-byte control loops on every host, arm64 included.
  - **Metal**: HLSL→MSL translations cached in memory and on disk (#511),
    `SET_TEXTURE_BORDER_COLOR` honoured in the sampler (#476), and a vertex
    program's position invariant compiling (#563).
  - **The depth-snapshot chain**: a stale snapshot is released (#502) and a
    snapshot is the region the texture names (#507) — the pair the eviction
    work in #499 had to land behind.
  - **New HLE surface**: `cellSysconfOpen`/`cellSysconfAbort` (#564),
    `cellSysutilNpEula` answering through its callback (#542), sceNp tickets,
    account region and network time as OFFLINE (#543), the cellNetCtl
    net-start dialog (#503), `cellPadInfoSensorMode`/`SetSensorMode` (#565),
    and `ps3_host_quit` so the close button and Cmd+Q reach the guest (#544).
  - Plus `SPU_DIRECT` tail calls (#510), atomic `event_status` (#492),
    `SPU_IRQWAIT_DIAG` (#491), per-thread HLE→guest callback stacks (#489),
    `lift_jobmods` at the link base each header names (#488), and
    `ppu_lifter --insn-patches` (#539).
- **v0.19.0, 5 PRs.** `PS3_AA=smaa` (the reference SMAA 1x, high preset),
  `PS3_VIBRANCE` and `PS3_CONTRAST` in the Metal present pass, all off by
  default (#470). The depth-bounds test emulated where the backend has none
  (#694), and `SET_ZMIN_MAX_CONTROL`'s depth clamp honoured (#693). cellGame
  reports 40 GiB − 256 KiB free above 4 GiB, so `hddFreeSizeKB * 1024` cannot
  wrap — inFAMOUS 2 refused to boot with 41.7 GB free (#692). And
  `ps3_env_once()`, which looks an environment switch up once per name and
  takes `getenv` off the SPURS job, workload dispatch and cellFs paths (#515).
- **v0.20.0, 1 PR.** `PS3_UPSCALE=metalfx`, MetalFX spatial upscaling in the
  Metal present pass, off by default (#785).
- **v0.21.0, 1 PR.** The PPU lifter reads the time base for `mfspr 268/269`,
  which had lifted to a no-op and stopped *Heavenly Sword*'s frame clock
  (#854). Their issue #664, four bugs found running a real libspurs_jq, led to
  #845 and #846.
- **v0.22.0**: the remaining part of their issue #664, lv2 syscall 352 and the
  page attributes a real libspurs_jq asks for.
- **v0.23.0**: the scissored clear they gave the shared draw engine and Metal
  (#560) is what Vulkan and the D3D12 live renderer do now, too. *Twisted Metal*'s
  split screen was black without it.

### deucebucket — [@deucebucket](https://github.com/deucebucket)
- Reported that `fw_spu/` was tracking decrypted firmware PRXs and lifted C,
  against our own firmware policy (#210). It came out in #212.

### bojogon7 — [@bojogon7](https://github.com/bojogon7)
- Added [AnyPS5](https://github.com/boykopovar/AnyPS5) to the README's list of
  sibling recompilation projects (#209).

### n0madic — [@n0madic](https://github.com/n0madic)
Fixes from a *SoulCalibur II HD* port
([n0madic/Soulcalibur2HD-recomp](https://github.com/n0madic/Soulcalibur2HD-recomp)):
- **An SPU thread runs the image its own bytes identify** (#362), not
  whichever registered image has code at its entry point. SPU user events
  find the port the PPU binds (#363).
- **NV3089's 12.4 source origin** (#358): copies were 256 times too short.
- The D3D12 vertex program cache keyed on the program (#361), which took
  most D3DCompile calls off the FIFO thread.
- `cellGameBootCheck` game type from PARAM.SFO (#359), and the msg-dialog
  NONE/INVALID button codes (#360).
- **v0.18.0, 9 PRs.** Shadow compare is `depth FUNC reference`, not the
  reverse (#424) — it had been backwards, so every shadow test was inverted. A
  depth surface read as a texture converts on the GPU, with eviction from full
  surface and zeta tables (#499). 3D texel coordinates divide by depth (#482),
  the vertex program branches on the transform branch bits with leaders up to
  slot 544 (#485), WPOS counts pixels on antialiased targets (#446), and the
  depth formats present their one channel on every crossbar source (#501). A
  flip in the FIFO restores `ZSTENCIL_CLEAR_VALUE`, and a 0 clear value is the
  near plane (#526). Frequency 1 under a modulo divider bit is one element for
  the whole draw (#547). A thread created above its creator's priority runs
  until it blocks, under `PS3_PRIO_START=1` (#416).
- **v0.19.0, 13 PRs.** **Tiles over main memory are tiled for every RSX
  access** (#569), where they had been read and written linearly; a title's
  SPU depth-of-field job depends on it. DXT 3D textures go up as volumes in
  NVIDIA's VTC slice order (#585), and a recreated depth target's snapshot is
  released once (#604). The MSL cache names the translator by a hash of its
  sources (#609). On macOS: a Quit menu item and no alert sound on a key
  press (#613), a window that keeps its aspect ratio and
  `PS3RECOMP_FULLSCREEN` (#614), and the pad-0 keyboard fallback there and
  with SDL (#612). `PS3_DEV_FLASH` may name several roots (#605), cellAudio's
  `AUDIO_WAV`/`AUDIO_PEAK` on the POSIX mix thread (#606),
  `PS3RECOMP_ATRAC_LGPL=OFF` (#611), `ppu_loader` with MinGW GCC (#610), and
  two tests linked and run in CI again (#607, #608).
- **v0.20.0, 14 PRs.** SPU: the drain resume resolves through the resident
  code spans, like indirect dispatch and the interpreter rejoin (#799); SPU
  DMA maps the SPU thread local-store window at `0xF0000000 + spu_num *
  0x100000` (#800); a lifted call bracket publishes its return pc for the
  whole call (#801); and `sys_spu_thread_write_snr` reaches the policy
  contexts of a SPURS instance's SPU threads (#802). `SPURS_IDLE_PROBE=0`
  admits work as the real kernel does (#756). GCM: get is published before an
  NV4097 semaphore release (#797), and `PS3RECOMP_GCM_REPORT_BUSY_SCALE` lets
  `GET_REPORT` time stamps leave out the walker's drain time (#753). Metal
  submits a full record array mid-frame instead of dropping the rest (#719),
  and that cap and the draw engine's texture cache size can be set at build
  time (#719, #798). cellSaveData gains `cellSaveDataUserListAutoLoad` and
  `cellSaveDataUserListAutoSave` (#789), and its directory list carries each
  save's `listParam` (#790). sceNpTrophy reports no required disk space once a
  set is installed (#791), and `cellGemGetState` answers
  `CELL_GEM_NOT_CONNECTED` for a missing controller (#792). On macOS,
  `test_sys_fs` and `test_ppu_thread_join` link, and a POSIX detach waits for
  a finished thread's epilogue (#717).
- **v0.21.0, 2 PRs.** A converted-vertex cache in the draw engine: a repeated
  draw is not fetched, converted and staged again. Metal implements it;
  `PS3RECOMP_ENG_VCACHE=0` turns it off and `PS3RECOMP_ENG_VCACHE_STATS=1`
  prints the hit rate (#718). `rsx_present_thread_now` is defined on Windows,
  so the Vulkan build links there (#850).
- **v0.22.0, 1 PR.** Vertex programs read the transform branch bits at run time,
  so one compiled program serves every value, on all three backends (#757).

### kalpakprod — [@kalpakprod](https://github.com/kalpakprod)
- `CELL_FS_O_*` flag values corrected so `O_CREAT` creates (#349).
- `/dev_hdd1` maps to a writable host root with its cache directory (#350).
- Syscall 14 classifies lock-line addresses by guest segment (#341).

### rigaz29 — [@rigaz29](https://github.com/rigaz29)
**The D3D12 backend's guest-shader pipeline, and the GCM FIFO walker.** 33 PRs
in **v0.18.0**, their first release here, and the largest single body of new
capability in it.
- **D3D12 guest pipelines**: guest depth/stencil state and samplers are folded
  into the guest-FP pipelines (#558), with depth surfaces per zeta offset that
  are readable as textures and FP depth export (#559). Indexed triangle lists
  are drawn with their own indices rather than being expanded (#530). Guest
  textures stage through a shared upload ring with least-recently-used slots
  (#579), vertices are converted once per draw (#518), and a small batch can be
  held back across two flips (#583). The texture-slot SRVs that were
  overwriting the SRV heap are gone (#557). New `D3D12_VSYNC=0` (#575) and
  on-demand RenderDoc capture with resources named in guest terms (#561).
- **GCM FIFO walker**: NOP runs are passed over and 3D method runs decoded a
  command at a time (#554); vertex-program methods are taken first, with one
  diagnostic gate per FIFO word instead of one per method (#548); the drain's
  own ring recycle counts as the JUMP to begin (#553); `GCM_PARK_GRACE_MS`
  bounds how long a park may stand (#531). GCM handlers run from blocked
  semaphore waits on Windows (#576).
- **PPU loader and lifter**: guest stores inline, to match the inline loads
  (#573), on a cheaper access sequence — memory-model copy, one compare, a
  branch hint (#574). The SPU reserved-line bitmap is tested inline on guest
  stores (#534), and the reservation is re-checked once the lock-line lock is
  held (#522).
- **Diagnostics**: `SPU_INTERP_STATS` now says where the interpreter was
  entered (#523), `PS3_SAMPLE_DRAIN=1` samples only the RSX drain thread (#520)
  with exact attribution under `PS3_SAMPLE_RVAS` and a one-thread fast path
  (#568), an ftrace span is recorded per HLE import call with its own report
  section (#580), and the remaining hot debug switches are read once rather
  than per event (#519, #521, #527).
- Also: `sysPrxForUser` lwmutex on an atomic lock word with a fast path for
  leaf HLE imports (#577), named runtime host threads (#567), the interpreter
  rejoining inside resident regions (#525), per-hop hook fast paths (#533),
  CMP (11-11-10) attribute decode (#529), swizzled decode that steps the offset
  instead of re-interleaving each texel (#578), an empty XInput slot polled once
  a second instead of every frame (#581), and `--merge-chunks` in the SPU
  program build (#549).
- **v0.19.0, 4 PRs from God of War HD and Ascension.** SPURS: `CellSpurs2`
  with 32 workloads, `cellSpursInitializeWithAttribute2`, Taskset2/Task2 and
  tasks an SPU creates (#629). GCM: `GCM_FIFO_SEGMENT` hands the command ring
  out in segments, as libgcm does (#566); offset tables follow map and unmap,
  a report waits for the SPU task round it signals, FP helpers are emitted on
  branched programs, and X16 and DDX/DDY are handled (#635). PPU: per-thread
  caches for HLE NID lookups, profiler breadcrumbs and indirect-call targets,
  and exact VMX converts (#634).
- **v0.23.0: `SPU_FLOAT_RZ=1` on x86** (#632, taken in with #989). SPU single
  precision runs as host instructions at round toward zero, with the results of
  the exact path, as @tekulvw's #479 does it on ARM. Also their SSE4.1 quadword
  shifts.

### MaChInEgUn3 — [@MaChInEgUn3](https://github.com/MaChInEgUn3)
First release here, 5 PRs in **v0.18.0**.
- **`VK_DRAW_BATCH=1`** records engine draws, snapshots, uploads and clears
  into a single Vulkan submission instead of one per operation (#532), with
  readback staging reused and changed textures refreshed in place (#552).
- **WPOS follows the RSX's own window convention** — `SET_SHADER_WINDOW`
  origin and pixel centres (#589).
- Straight quadword load/store sequences run in the SMC microstep on a tight
  loop (#571), and halt and `iret` longjmp without unwinding on 64-bit Windows
  (#572).
- **v0.19.0, 6 PRs.** **Relocatable SPU lifts** (#636): `spu_lifter.py
  --reloc` lifts position-independent code once and runs it wherever a title
  copies it in LS (one capture saw 299 loads at 299 addresses). Quadword LS
  access as one load/store and a `pshufb` word swap on SSSE3 x86
  (`SPU_LS_VEC`, #637). MFC parameter channel writes latch without `mfc_for`
  (#626, applied by hand as its 14-line change). The lock-line spin sleeps
  after about 1 ms (#666), the holder list is a contiguous, prefetched array
  (#672), and `SPURS_IDLE_MAX` caps the kernel's idle back-off (#659).
- **v0.20.0, 2 PRs.** The Vulkan engine honours the blend constant factors
  (`0x8001`..`0x8004`) and `SET_BLEND_COLOR` (#782), and
  `PS3_USLEEP_WAIT_US=<n>` waits sub-millisecond sleeps on a high-resolution
  timer (#628).
- **v0.21.0, 3 PRs.** `spu_shufb` on SSE4.1 in nine vector operations with no
  byte swaps, proven against the reference by a brute-force test over every
  selector pair (#716). `SPU_LS_PROBES=0` compiles the local-store diagnostics
  out of lifted code (#841). `PS3_SAMPLE` keeps its thread handles between
  rounds, says when `SAMP_MAXT` is hit, and `PS3_SAMPLE_RANKS` sets the report
  length (#842).
- **v0.22.0, 2 PRs.** `SPU_LOCKLINE_STATS=1` times contended waits on the SPU
  lock-line lock and names the thread and code that held it (#905). Opt-in
  `PS3_CLOCK_STEP_CAP=<ms>` caps how far the guest clocks advance per flip, so
  a title slows down instead of taking large steps (#911).

### xuxinsss — [@xuxinsss](https://github.com/xuxinsss)
First release here, 2 PRs in **v0.18.0**.
- **The runtime builds with plain MSVC (`cl`)**, not only clang-cl (#588) —
  five files across the SPU and PPU, mostly SIMD intrinsics and statement
  expressions that only the Clang front end accepted.
- lv2 syscall 22 is registered as `_sys_process_exit` (#587).
- **v0.19.0, 3 PRs.** The lifter recovers a module's TOC from the OPD
  majority when there is no `.got` section name (#691); the main thread's
  stack address and size are filled in after it registers (#596); and D3D12
  presents the CPU-blit scanout when a frame has no RSX commands (#695).
- **v0.20.0, 1 PR.** The default SPU workload registry holds 4096 entries,
  up from 256, so the SPU Test benchmark's 1024 task-image fingerprints all
  register (#787).
- **v0.21.0, 5 PRs.** D3D12 decodes fragment programs past 4 KiB, to their
  END, for hashing, translation and constants (#879). The project template
  honours the Vulkan option on Windows (#880). The SPURS PM-hop benchmark
  records the hop before waking the next worker (#882). Guest point size and
  point-sprite coordinates on Vulkan (#885), and on D3D12, which had dropped
  non-indexed point draws, as quads (#886).
- **v0.22.0, 38 PRs.** The legacy D3D12 renderer, default changes: the per-draw
  alpha test in guest shaders (#928), `INLINE_ARRAY` draws (#926), strips and
  fans that continue across index batches and honour the restart index (#922),
  the guest's LOD limits (#878), whole mip chains (#959), 1:1 surface copies
  replayed in draw order (#954), a texture slot reused only after all of its
  rows are compared (#918), and less repeated work per draw (#919, #923, #924).
  - Opt-in there: compiled shaders and pipelines kept on disk (#930, #932,
    #956), pooled heaps for compressed textures (#931), reused HLSL (#933),
    shared texture views and descriptor tables (#925, #960), prepared vertex
    layouts (#927), larger draw and vertex budgets (#915, #952), depth surfaces
    sampled while still bound (#887), and faster target, state and pipeline
    lookups (#944, #948, #949, #958).
  - SPU and SPURS: job images are staged straight into the context's local
    store, which saves a 256 KiB copy per job (#917), and a job's completion
    pointer is read only after a valid mailbox reply (#914). AVX-512 builds
    round `fma` with lane masks (#920). Opt-in: vector lookups for `shufb`,
    `rotqby` and the estimate tables (#945), packed VMX float operations
    (#942), AVX-512 extended-range repair (#963), exact fingerprint reuse
    (#943), and no clearing of memory a job image is about to fill (#962).
  - The FIFO tail is published before a ring is recycled with GET at its start
    (#916), and a missing AutoLoad2 slot reports no data (#881). 2D FIFO
    offsets are kept out of the draw state (#950, first as an opt-in).
    Opt-in: a high-resolution frame clock in the project template (#921), and
    SPURS Task2 on top of pclapida's #848 (`PS3RECOMP_SPURS_TASK2`, #786).

### feanor-noldorin — [@feanor-noldorin](https://github.com/feanor-noldorin)
First release here, 1 PR in **v0.18.0**.
- **cellFs repositions the stream when a fd switches between reading and
  writing** (#456), which the C library requires and the previous code did
  not do — a read after a write returned bytes from the wrong offset. Comes
  with two new tests.

### Tzeentchnet — [@Tzeentchnet](https://github.com/Tzeentchnet)
First release here, 1 PR in **v0.18.0**.
- **Duplicate clear-presented flips are skipped in D3D12, and only those**
  (#486) — the narrow form matters: a title that legitimately presents the
  same cleared frame twice still gets both.
- **v0.19.0, 2 PRs.** The Apple Silicon setup docs match CI (#656), and
  macOS walker profiling is bounded by elapsed time (#657).
- **v0.20.0, 2 PRs.** The release archives are a self-contained developer
  SDK — template, scaffold sources, `libs/`, CMake modules and Python
  requirements — so `PS3RECOMP_DIR` can point at an extracted bundle, and the
  staged bundle builds and boots the synthetic title before it is archived
  (#655). The live-draw D3D12 fence waits are validated (#713).

### DriifterSelf — [@DriifterSelf](https://github.com/DriifterSelf)
First release here, 5 PRs in **v0.19.0**.
- **D3D12 descriptor capacity** (#600): descriptor ranges cover all 16
  texture units instead of 4, the offscreen target limit goes from 16 to 64,
  linear texture row pitch is tracked from `SET_TEXTURE_CONTROL3`, and
  `D3D12_NO_DBG` turns off the debug layer.
- `QUAD_STRIP` and `POLYGON` primitives in D3D12 (#617), and unnormalized
  texture scaling in the fragment-program pipeline (#618).
- Missing vertex attribute components expand with w = 1.0 (#597), and a
  `cellSysutilNpEulaCheck` legacy stub (#616).
- **v0.20.0, 10 PRs.** In the fragment program decompiler, `RSX_FP_SAFE_DIV=1`
  guards `DIV`, `RCP` and `_rsx_inv_w` against zero-division NaNs, with the
  NV40 infinities kept by default (#601). D3D12: the fallback projection
  fires only on an all-zero matrix, so mirrored or rotated matrices with a
  non-positive `c00` are no longer replaced (#771); slotted-VS FP PSO cache
  entries stay valid across `vp_gen` bumps (#774); and the offscreen target
  and shader/PSO caches are larger (#780). CMP (11-11-10) vertex components
  are preserved (#775). lv2: `sys_gpio_set` and `sys_gpio_get` (630, 631), and
  a guest stack unwind in the watchdog (#767); the HLE in-flight slot is
  cleared when a handler returns (#776). Files: the transient retry loop
  skips directories and `EINVAL` (#768), and guest `/dev/null` is the host
  `NUL` device on Windows (#770). SPURS: `cellSpursGetJobChainId` (#777).
- **v0.21.0, 3 PRs.** Opt-in `PS3RECOMP_SPU_JOB_KERNEL_OVERLAY=1` writes the
  SPURS kernel context for job binaries without a Ver13 JOBCRT (#779).
  `build_spu_workloads.py --code-end-at-word` ends a lift at trailing data in
  single-segment SPU ELFs (#781). The `_cellSpursSendSignal` and idle
  job-chain logs are capped (#899).
- **v0.22.0, 1 PR.** `_cellSpursLFQueuePushBody` (#766): a PPU push to a SPURS
  LFQueue reaches the SPU instead of being dropped (#686).

### MaxLeiter — [@MaxLeiter](https://github.com/MaxLeiter)
First release here, 7 PRs in **v0.19.0**: a conformance pass over lv2.
- **Sync primitives** (#621): trylock `EDEADLK`, timeouts, rwlock timed locks
  and destroy rules, lwmutex `EBUSY`.
- **Events and threads**: event queue destroy honours its mode, and a timed
  receive runs to an absolute deadline (#622); the Windows join no longer
  frees the slot under the exiting thread (#623).
- **SPU**: thread group destroy while running, start state and error returns
  (#624); ordered channel wakeups, a masked `RdEventStat`, a word-sized SRR0
  and an aligned atomic LSA (#619).
- **Files**: SDK open flags and error codes in `sys_fs`, and
  `EBADF`/`EMFILE`/`EINVAL`, file times and dot entries in cellFs (#620).
- HLE heap `delete_heap` and bounds, and `boot_main`'s window close quitting
  through `ps3_host_quit` (#625).

### MatRanc — [@MatRanc](https://github.com/MatRanc)
First release here, 9 PRs in **v0.19.0**.
- **cellFs**: `cellFsAioWrite` alongside `cellFsAioRead` (#641), and
  `cellFsFtruncate` on the active fd table (#645).
- **cellGcm**: the context end at the wrap JUMP slot, `begin + size - 4`
  (#648), and opt-in handler delivery from a dedicated thread,
  `GCM_HANDLER_THREAD=1` (#647).
- **cellSpurs**: `argTaskset` carried through the taskset attribute (#643),
  `maxContention` clamped and `cellSpursRequestIdleSpu` implemented (#649).
- `sys_memory_container_get_size` semantics fixed and syscall 350 registered
  (#644); stereoscopic 3D resolutions reported unavailable by cellVideoOut
  (#642); the templates use Vulkan on Linux when it is built (#640).
- **v0.20.0, 20 PRs**, several from an *MLB The Show 16* port.
  - **cellSpurs**: workload `maxContention` read from the guest stack (#646);
    the task attribute's descriptor form auto-detected, which lets MLB's Bink
    task decode movies (#708); real workload shutdown and wait, bounded by
    `SPURS_SHUTDOWN_MS`, with the BUSY code the title retries on (#711);
    `CellSpursQueue` at its SDK layout, and `cellSpursQueuePopBody` (#832);
    the job `$sp` word 1 holds the available stack bytes (#829).
  - **cellGcm**: the interrupt thread gets a guest PPU thread's host stack
    (#698), `cellGcmSetPrepareFlip` returns the buffer id (#703), and an unmap
    clears a mapping's partial last page (#704).
  - **Files**: one AIO submit path and id space in cellFs, with AIO writes
    pre-faulted (#700); failed and short writes reported (#705); one fd space
    shared by `sys_fs` and cellFs (#707); `cellGameDeleteGameData` translates
    its guest `dirName` (#830). Memory containers reserve from the default
    pool (#699).
  - **RSX**: `TXD` in the fragment decompiler (#701), the guest's polygon
    offset in Vulkan, which MLB's shadow casters need (#702), and the
    component remap for `Y16_X16_FLOAT` (#836).
  - **Build and tests**: hardware `fmaf()` for VMX on arm64 (#834),
    `PS3RECOMP_SPU_RETURN_ENTRIES` exposes `--return-entries` in CMake (#831),
    the SPU `run_tests.sh` passes 11/11 (#709), and `test_ps3_tprof`'s
    capture window is wide enough for macOS CI (#837).
- **v0.21.0, 9 PRs.** `PS3RECOMP_TRACE=<file.json>` writes a per-thread frame
  timeline in Chrome trace JSON: SPU runs and channel waits, RSX waits,
  contended PPU sync waits and flips (#650). `PS3_LWCOND_REAL=1` gives a real
  `sys_lwcond` with timeouts and real EBUSY-checking
  `sys_lwcond_destroy`/`sys_lwmutex_destroy` (#706).
  PPU float results match the console for three
  of #823's four groups: the default QNaN for negative sqrt, one rounding for
  `fmadds` and its family, and `stfs` storing the ISA's bit selection (#844).
  From #664: a PRX export sees its stack arguments past the eighth (#845), and
  a policy module sees its own EA in `wklCurrentAddr` (#846). `spu_drain_call`
  returns early on a plain return (#888). Vulkan: a 1024-entry framebuffer
  cache with O(1) lookup (#892), and a readback present copies only the centre
  pixel unless a frame dump is due (#893). Metal keeps a persistent
  `MTLBinaryArchive` pipeline cache under `PS3RECOMP_MSL_CACHE`, and
  `PS3RECOMP_METAL_VSYNC=0` turns display sync off (#895).

### StepanovGV2021 — [@StepanovGV2021](https://github.com/StepanovGV2021)
First release here, 1 PR in **v0.19.0**.
- **cellGcmSys reports 249 MiB of local memory** (#660). *Bleach: Soul
  Resurrección*'s allocator keeps a block size in 28 bits; 256 MiB needs 29,
  stored as zero, and the title spun at 100% CPU on its first allocation.

### ohkora — [@ohkora](https://github.com/ohkora)
First release here, 2 PRs in **v0.19.0**.
- A contended `sys_lwmutex_trylock` returns `CELL_EBUSY` (#684), and cellPamf
  reader calls on an uninitialised reader return `INVALID_ARG` (#685).
- **v0.20.0, 1 PR.** A SPURS job chain carries on from where it stopped, and
  a Run that finds the chain busy is no longer dropped (#784). *PlayStation
  All-Stars Battle Royale* appends to its chain every frame; it re-ran every
  job ever queued and froze on its title screen.
- **v0.22.0**: their issue #686, PPU pushes to SPURS LFQueues being dropped, led
  to the queue's implementation (#766).

### mmkzer0 — [@mmkzer0](https://github.com/mmkzer0)
First release here, 1 PR in **v0.19.0**.
- **The SPU interpreter decodes through one 2048-entry table** indexed by
  `insn >> 21` (#688), generated by `tools/gen_spu_interp.py` and checked for
  freshness, in place of a cascade of switches that a profile put at up to 37%
  of an interpreted job queue's worker CPU. Decode only; execution is
  unchanged.
- **v0.20.0, 7 PRs.** **SPU semantics measured on a console** (#793): `fesd`
  sign, invalid double-precision words, and `cflts`/`cfltu` at small scales.
  **lv2** (#794): `sys_ppu_thread_exit` is syscall 41 and slot 42 answers
  `ENOSYS`, from the stock firmware syscall table; semaphore and rwlock calls
  pin their slot until they return; and a destroyed event queue waits for the
  calls already inside it. Firmware answers in cellPad and cellGame for
  `NO_DEVICE`, the port bound and `cellGamePatchCheck`'s PARAM (#795);
  deleting a `sysPrxForUser` heap frees its blocks (#796). The POSIX cellAudio
  mixer is paced on the clock at 187.5 blocks a second, with the device queue
  as a guard, where it had run about 5% fast and let music drift behind the
  picture (#826). An opt-in Apple AArch64 context switch for cellFiber
  (`-DPS3RECOMP_FIBER_BACKEND=aarch64`, #827), and the Windows CI build on a
  pinned LLVM 22 clang-cl (#828).

### Dustin Robson — [@djrobson5](https://github.com/djrobson5)
First release here, 4 PRs in **v0.20.0**, from a *Folklore* port on macOS.
- **Pad face buttons map by position** (#810): on a Nintendo-layout pad the
  bottom button is Cross, not the button printed A. This changes the default
  for those pads; `SDL_GAMECONTROLLER_USE_BUTTON_LABELS=1` restores the old
  mapping.
- A draw under a scissor the title wrote empty is dropped, rather than drawn
  unclipped (#811); Folklore's empty gauges had drawn to the screen edge.
- Metal writes `[[point_size]]`, so guest points draw at the size the RSX set
  instead of the driver's choice (#813).
- Opt-in sharing of one own-target copy between a pass's draws,
  `PS3RECOMP_ENG_FEEDBACK_PER_PASS=1` (#814).
- **v0.22.0, 1 PR.** The RSX's 2D engines no longer write the 3D draw state: a
  FIFO subchannel belongs to the object bound to it (#815). *Folklore*'s leaf
  cards had drawn as black boxes, and so had *Gran Turismo 5*'s foliage, which
  nycdubliner confirmed. The same rule now routes the FIFO walker, which is how
  the missing memory copy engine turned up.

### pedrowallybandeira — [@pedrowallybandeira](https://github.com/pedrowallybandeira)
First release here, 3 PRs in **v0.20.0**.
- `cellFsAllocateFileAreaWithoutZeroFill` gives the file its size (#714), and
  `cellFsReadWithOffset` and `cellFsWriteWithOffset` in `ppu_fs` (#715).
- A SPURS job chain's jobs see an SPU number its priority table allows
  (#803).
- **v0.21.0, 1 PR.** `SPURS_JC_PARALLEL=1` runs a job chain's jobs on a pool
  of host threads up to its `maxContention`, draining at every sync point and
  keeping chain order; job-guard notifies no longer lose credits in either
  mode (#712).

### zeropaulsy — [@zeropaulsy](https://github.com/zeropaulsy)
First release here, 1 PR in **v0.20.0**.
- **lwmutex unlock hands the lock to the oldest waiter** (#822), as lv2 does.
  A thread that dropped and retook the lock in a loop always won the race, and
  *LittleBigPlanet 2*'s init took about 70 s or never finished.

### CapTiveEel20 — [@CapTiveEel20](https://github.com/CapTiveEel20)
First release here, 1 PR in **v0.20.0**.
- **On Windows, the timebase and system time count from host boot** (#788),
  as on POSIX and on a PS3, rather than from the first call in the process.
  *Civilization Revolution* had seeded the same map on every launch.

### Lincoln16yyy — [@Lincoln16yyy](https://github.com/Lincoln16yyy)
First release here, 1 PR in **v0.20.0**.
- `ps3_hle_unresolved`, defined but never called, is wired in: each distinct
  unresolved NID is reported once, `PS3_HLE_UNRESOLVED=ok|fail` works, and the
  first hit dumps the call's registers and stack arguments (#697). The default
  is unchanged.

### Dysasm — [@dysasm](https://github.com/dysasm)
First release here, 9 PRs in **v0.21.0**: a sweep of the HLE modules against
the console's own layouts and codes, each with a test.
- **v0.22.0, 2 PRs.** `cellVideoOutGetDeviceInfo` and `cellAudioOutGetDeviceInfo`
  in the console's layout: every display and sound mode a game read was shifted,
  and the port type, state, latency and refresh rates were wrong (#858). The
  `cellPamf` reader stores picture size and sample rate big-endian, and the
  filter id goes to the guest's address (#862).
- **Module error codes on the firmware's bases** across about 40 module
  headers: sysutil, NP, codecs, SPURS, input and network (#855).
- **A differential firmware-call trace**: `PS3_CALLTRACE=<file>` writes every
  HLE call and syscall as JSONL, with capture tools and `tools/hle_diff.py` to
  diff two runs (#863).
- Guest layouts and byte order: cellSync2, cellDaisy and cellUserInfo
  (#860); cellGifDec and cellJpgDec (#856); the cellL10n converters (#861); cellKb and cellMouse, with the SDK device maximum and
  6-byte mouse data (#865).
- `cellRtcTickAddYears`/`AddMonths`, the export and import callbacks, and
  `cellSheapAllocate` on guest addresses (#864). `cellMsgDialogProgressBar*`
  check the open dialog's bars (#866). cellSaveData: `ListSave2`/`ListLoad2`
  callbacks, `AutoSave2` and `cellSaveDataEnableOverlay` (#867).

### petralithic — [@petralithic](https://github.com/petralithic)
First release here, 5 PRs in **v0.21.0**.
- **An SPU group join answers EFAULT for NULL outputs**, as lv2 does and
  libsre's SPURS handler expects, and reaps the host threads of SPU threads
  that had already finished (#871).
- `cellSaveDataListAutoSave`, on the ListAutoLoad path (#873). The lv2 sync
  diagnostic switches are looked up once, not on every wait (#872), and the
  SPU image tools start under `python -I` (#874).
- On Apple silicon: the monotonic clock without a hardware divide, the
  timebase ratio in one atomic word, and a NEON reservation-lost poll (#877).

### Simon3Sarkis — [@Simon3Sarkis](https://github.com/Simon3Sarkis)
First release here, 1 PR in **v0.21.0**.
- **`fres` and `frsqrte` return the Cell PPU's table estimates** (#852),
  measured on a real PS3 over every single-precision mantissa, instead of
  exact `1/x` and `1/sqrt(x)`; 385 of 408 captured console results differed
  before.

### dean-k-pearce — [@dean-k-pearce](https://github.com/dean-k-pearce)
- **Issue #823**: four groups of PPU float results that differ from a real PS3
  (sqrt NaN sign, `fmadds` rounding, `fres`/`frsqrte`, `stfs`), checked
  against 100,100 expected results. With #844 and #852 in **v0.21.0** none
  differ, and they re-ran the check on the combined tree to show it.

### locossaurorex — [@locossaurorex](https://github.com/locossaurorex)
First release here, 5 PRs in **v0.22.0**.
- **The alpha test reads its reference in the colour target's own format**
  (#966), and draws without a guest program obey it on Vulkan and Metal (#968).
- Convolution filters sample linearly on every backend (#967), and signed 8-bit
  textures are uploaded as signed formats, so normal maps cross zero smoothly
  (#969).
- On Linux and macOS an SPU DMA that touches a thread stack's guard page is
  skipped and logged instead of crashing the host (#971).

### kannibalk1w1 — [@kannibalk1w1](https://github.com/kannibalk1w1)
First release here, 6 PRs and three commits of #978 in **v0.22.0**, written
while bringing *Tokyo Jungle* to the Steam Deck.
- **Controllers**: SDL calls and the Vulkan window's event pump share a lock,
  which fixes a crash at launch on the Steam Deck (#937). Opt-in
  `PS3RECOMP_PAD_THREAD=1` polls and rumbles on a thread of its own (#979), and
  `PS3RECOMP_PAD_RUMBLE=<percent>` sets the strength (#982).
- **Draw engine** (from #978): a cheaper check for changed textures, a fragment
  program's analysis kept until its code changes, and an SSE4.1 vertex fetch.
- `vperm` lifts to two `pshufb` on SSSE3 hosts (#975).
- `PS3_MODS_ROOT` reads replacement files from a mods folder (#980), and a port
  can hook trophy unlocks to draw its own pop-up (#976).
- **v0.23.0, 5 PRs for the draw engine and Vulkan.** Converted vertices stay in a
  block the GPU keeps (#985). A draw copies only the vertex constant rows its
  program names, and draws with the same textures share a descriptor set (#986).
  A render target honours the surface clip's origin (#987), and a depth-only pass
  no longer claims the surface at a leftover colour address (#990). Optional FXAA
  on the displayed picture (#988). Each comes with a test.
  Three more commits come from #938 and #978: depth and shadow maps read as colour
  are converted on the GPU, released images wait for the open batch instead of
  ending it, and `PS3RECOMP_VK_KICK=1` submits without waiting.

### Deftones565 — [@Deftones565](https://github.com/Deftones565)
- **Vulkan, v0.23.0**: handing recorded draws to the GPU without waiting for them
  is patch 0080 of their
  [Tokyojunglevulkan](https://github.com/Deftones565/Tokyojunglevulkan) (MIT),
  which *@kannibalk1w1* rewrote for the toolkit's backend.

### arithon-f — [@arithon-f](https://github.com/arithon-f)
First release here, 3 PRs in **v0.22.0**.
- **HLE imports that take a float or double get it from the FP registers**, with
  the integer arguments after it in the right slots (#940).
- Trophy game and trophy info reach the guest big-endian (#939).
- On macOS the main thread pumps the window's events, not a main-queue block,
  which macOS 27 stops with a trap (#941).

### Pepe424 — [@Pepe424](https://github.com/Pepe424)
First release here, 1 PR in **v0.22.0**.
- `cellAudioSetPortLevel` and a port's initial level are honoured, and a level
  of 0 is silence (#964).

### manueltarouca — [@manueltarouca](https://github.com/manueltarouca)
First release here, 1 PR in **v0.22.0**.
- **The project template presents each flip once** (#974). It showed every flip
  twice, which doubled present counts and could cost a refresh.

### riverzhou — [@riverzhou](https://github.com/riverzhou)
First release here, 1 PR in **v0.22.0**.
- Three diagnostics for data passing between SPU and PPU: `EVT_PUSH_WATCH` logs
  the pushes to one event queue, `SPU_PUTLOG` the first SPU writes, and
  `SPU_GETWATCH` every DMA read of an address (#934).
- Ported *Initial D Extreme Stage* on ps3recomp (#935).

### pclapida — [@pclapida](https://github.com/pclapida)
First release here, 1 PR in **v0.22.0**.
- **A SPURS task is told which task it is by the dispatch that runs it**, not by
  globals that two dispatches could overwrite (#848).
- **v0.23.0: *Twisted Metal* in game on Windows.** #870 and thirteen more commits
  from their fork. A match now draws whole, correctly lit frames on the D3D12
  live renderer.
  - D3D12 live: the depth bounds test, shadow maps read from the depth buffer with
    the hardware comparison, colour target selectors 0 and 2, packed reads of
    depth and float surfaces, NV3089 copies that go through guest memory, and
    fewer feedback copies.
  - GCM: a semaphore acquire that waits in place, hooks that let a title hold the
    walker or a copy until its SPU jobs are done (#870), and two ways to present
    every flip.

### ksknsjekss-netizen — [@ksknsjekss-netizen](https://github.com/ksknsjekss-netizen)
- **Issues #875 and #876**: a fixed memory size from lv2 syscall 352 and a wrong
  `cellVideoOutGetDeviceInfo` layout, each traced to its cause. Both are fixed
  in **v0.22.0**.

### LasVola — [@LasVola](https://github.com/LasVola)
- **Job lists.** Their [Tokyo Jungle fork](https://github.com/LasVola/tokyojungle)
  plays Survival mode from start to finish. It was the first to run the
  `JOBLIST` command of a job chain, which ps3recomp passed over without a word:
  none of that game's geometry and animation jobs had ever run. Ours is a
  smaller version, written from the command's format.

---

## Third-party code

- **ATRAC3 / ATRAC3plus decoders** (`third_party/at3_standalone`, used by
  `cellAtrac`) — from [FFmpeg](https://ffmpeg.org/), as extracted to a
  standalone library by the [PPSSPP](https://github.com/hrydgard/ppsspp) project
  (`ext/at3_standalone`). LGPL-2.1-or-later, kept as a separable component; see
  its `README.txt` and `COPYING.LGPLv2.1`.

- **SMAA** (used by the Metal engine's `PS3_AA=smaa`) — Jorge Jimenez et al.'s
  [SMAA](https://github.com/iryoku/smaa), MIT. The AreaTex and SearchTex
  tables and the MSL generated from the reference shader.

- **FXAA** (behind `PS3_AA=fxaa` on Metal and `PS3RECOMP_VK_POST_AA=fxaa` on
  Vulkan) — Timothy Lottes's FXAA 3.11, NVIDIA, BSD-3-Clause. Both are compact
  forms of it; the notice is in `third_party/fxaa/LICENSE.txt`.

---

## A note on AI-assisted contributions

Parts of this project — and some contributions to it — were developed with the
help of AI coding tools. That's welcome here: what matters is that every change
is understood, reviewed, and verified by a human before it lands. If you used an
assistant, just say so in your PR (several contributors have) and make sure
you can stand behind the result.
