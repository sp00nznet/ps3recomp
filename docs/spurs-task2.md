# Initial Task2 HLE: evidence and review scope

This implements the three entry points from #786 for the existing direct-task
runtime. It does not implement the complete firmware Task2 lifecycle. The review
revision adds actual HLE/worker tests, explicit dispatch identity and a notified
Join. It retains the initial cached-rejoin policy and the Destroy compatibility
stub; neither is claimed to be firmware-correct.

## Layout provenance

The structural reference is RPCS3 commit
[`9b8974d32e73c897a5fcd6bdf69413ca7e436b01`](https://github.com/RPCS3/rpcs3/blob/9b8974d32e73c897a5fcd6bdf69413ca7e436b01/rpcs3/Emu/Cell/Modules/cellSpurs.h#L1119),
not a moving branch or an SDK specification. No RPCS3 implementation is copied.

| Representation used here | Evidence | Limit |
| --- | --- | --- |
| Taskset2 size `0x2900`, 128 exit records at `0x1980`, 16-byte stride | `CellSpursTaskset2`, header lines 1119–1157 | Structure declaration only |
| TaskInfo at `0x80`, 48-byte stride; args/ELF/context/LS pattern at `0/0x10/0x18/0x20` | Same declaration, and the existing `spurs_taskset.h` builder | Not a task-ID lifetime rule |
| BinInfo BE ELF EA at `0`, sizeContext at `8`, reserved word at `12`, **16-byte** LS pattern at `16` | [`CellSpursTaskBinInfo`, lines 1178–1184](https://github.com/RPCS3/rpcs3/blob/9b8974d32e73c897a5fcd6bdf69413ca7e436b01/rpcs3/Emu/Cell/Modules/cellSpurs.h#L1178) | The original #786 comment incorrectly described the pattern as u64; the actual four-word read was already 16 bytes |
| Exit code at record `+8`; invalid marker `+14`; state low nibble at `+15` (`2` exited, `4` joined) | Existing ps3recomp `spu_taskset2_set_exit` and original spurs_test observations | **Not established by the RPCS3 header or an independent firmware trace**; retained as current runtime compatibility policy |

A local static cross-check of the original `spurs_test_ppu.elf` (SHA256
`b671f2d83ce49d5f2530ff2cdec735be1c687e1a58f6636dd5f8181d13667f8a`)
finds the BinInfo-shaped object at guest `0x281a0` / file `0x181a0`:
ELF EA `0x23580`, context size `0x8c00`, reserved `0`, LS pattern words
`00ff8000 00000000 00000000 000000ff`. The referenced address maps to an ELF
header at file `0x13580`. This corroborates the caller data representation;
it does not establish Join, ID reuse or Destroy behavior. No guest binary,
firmware binary, or lifted guest implementation is part of this change.

RPCS3's [Task2 PPU entries in that revision](https://github.com/RPCS3/rpcs3/blob/9b8974d32e73c897a5fcd6bdf69413ca7e436b01/rpcs3/Emu/Cell/Modules/cellSpurs.cpp#L4510)
are unimplemented. A successful RPCS3 HLE call therefore cannot certify these
semantics. In particular, the old claim that RPCS3 TTY success proves cached
rejoin has been removed. The known Attribute2 `0x80` versus reference `0x200`
size difference is unchanged and outside this revision.

## Identity and synchronization

`spu_workload_dispatch_task(image, size, context, taskset, taskid)` captures the
identity directly in the async job. Task2 checks its own object's size and
registered SPURS owner, not `g_ydkj_real_taskset_ea`. The generic context builder,
image-22 context path, and exit-triggered pending-task dispatch use that job's
identity. The signature matches pending #848/#883. The legacy async wrapper
retains its existing behavior for callers outside this change; this is not a
replacement for #883's broader event-owner routing or #884's queue lifetimes.

Join registers a scoped coherence watch and checks the record under the same
lock-line lock used by host exit publication and coherent guest stores. Code,
state, and the JOINED transition are one protected observation; the transition
also invalidates reservations. The callback latches a notification under a
per-call mutex. A publication between the predicate check and entering the
condition wait is remembered. The condition wait has no timeout or Sleep poll.
Unrelated writes/spurious wakes recheck the predicate. Lock order is guest
lock-line then waiter mutex; no thread holds the waiter mutex while acquiring
the guest lock. Watch removal under the guest lock finishes before destroying
the waiter. Guest output is written after releasing that lock.

This solves synchronization of the existing record, **not** which task instance
an ID denotes after reuse. Destroy still does not reclaim host resources, and a
taskset must remain alive while its tasks or Join calls use it.

## Tests and remaining boundaries

`python tools/test_spurs_task2.py` compiles and executes on native Windows and
POSIX. It uses the real Task2 HLE, taskset initializer/layout builder, async
dispatcher, ELF loader, SPURS context builder, exit publication and coherence.
The leaf is manufactured test code. Unrelated policy entry points, LV2 flag
allocation, instruction-wait wake and scheduler initialization are fixtures;
this is not a complete guest firmware or game run.

The test checks two concurrent creates with misleading globals, BE arguments
and original guest LS pattern, actual leaves and exit-to-Join completion;
exit before Join, publication in the check-to-wait gap, a separate joining
thread woken by a coherent store, code/state snapshot, reservation invalidation,
cached rejoin, optional output and invalid-record output preservation. Destroy
is tested only as its current stub. No test asserts a new ID reuse contract.

`--negative-control wake` removes the notification latch in a disposable
compilation unit: the deterministic check-to-wait test must stall.
`--negative-control identity` restores the global handoff there: the dispatch
identity assertion must fail. Neither option edits the source tree or runs in
the default CI invocation. Each full non-Vulkan workflow already runs all
`tools/test_*.py`, so the new fixture runs on Windows as well as Linux/macOS.

Creation now checks backing before accessing Task2 inputs, bounds the ELF size
probe to available backing, and rejects invalid ELF before publishing a slot.
The context backing check covers the existing dispatch diagnostics' `0x170`
read footprint; it is a host safety bound, not a firmware sizeContext rule.
These checks do **not** complete the creation transaction: a missing lift,
allocation failure or worker-start failure can still leave published task
state and return success, as disclosed by the initial PR. Exact failure error
mapping, rollback ownership, duplicate/concurrent Join and ID reuse, complete
Destroy and Attribute2 ABI remain open. Passing this fixture or full fork CI
does not resolve those contracts.
