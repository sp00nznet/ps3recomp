# Task2 HLE lifecycle and evidence

Enable with CMake **-DPS3RECOMP_SPURS_TASK2=ON** on the runtime build
(or define PS3RECOMP_SPURS_TASK2=1 when compiling runtime sources directly).
By default CreateTaskset2 and CreateTask2 follow the legacy path with the
128-byte attribute footprint and SPU exit array. The three additional PPU
calls return TASK_ERROR_NOSYS. The host fixture exercises both builds.

**-DPS3RECOMP_SPURS_OWNER_PORTS=ON** separately enables reuse of a numeric
event port by different SPURS instances. By default allocation uses a global
namespace. Both modes check the owner on delivery and detach. This switch
does not disable owner capture or permit delivery to an unrelated instance.

This revision implements the three #786 entry points for the existing direct
SPU-task backend: CreateTask2WithBinInfo, JoinTask2 and DestroyTaskset2. It also
repairs their CreateTask2 and Taskset2 construction/Attribute2 dependencies. The prior limited
candidate remains on `fix/pr786-review-20261129`; this revision does not preserve
its cached-rejoin policy or success-only Destroy stub.

## Sources and independent checks

The public layout reference is RPCS3 commit
[`9b8974d32e73c897a5fcd6bdf69413ca7e436b01`](https://github.com/RPCS3/rpcs3/blob/9b8974d32e73c897a5fcd6bdf69413ca7e436b01/rpcs3/Emu/Cell/Modules/cellSpurs.h#L1119).
Its Task2 PPU functions are unimplemented, so their success returns are not a
behavior oracle. No RPCS3 function implementation is copied.

Behavior was checked against a locally supplied PS3 4.93 `libsre.sprx`, the
module that exports cellSpurs. Encrypted input SHA256:
`71bd866d0bb6fec74800cfb16bd6c7da55661c49a2aabdfd40b05f0e61d46bb0`.
Decrypted ELF64 BE/PPC64 PRX SHA256:
`9e7ee6edc99b1d372686cf927b883b18f19ed4d32d1faf35e214cca4ae0737b6`.
The module was relocated locally with the project's lift_prx tool and inspected
with GNU PowerPC64 binutils under WSL. This is independent implementation work
from the observed ABI/state transitions, not a translated firmware function.
No firmware, relocated image, generated metadata, disassembly or lifted C is
included in the source tree or published patch.

A separate local QEMU PPC64 harness executed the original firmware's completed
and invalid-call paths. Only the imported memset operation was supplied by the
harness. It observed: null Join output -> NULL_POINTER; ID 128 -> INVAL; empty,
already consumed and claimed records -> STAT; completed Join -> original signed
32-bit code, cleared record/allocated bit/count; Destroy with an unjoined task
-> BUSY; destroyed WID -> INVAL; Attribute2 clears exactly 512 bytes, default
priorities 1/maxContention 8; nonzero seventh BinInfo argument -> INVAL.
This is a bounded user-mode firmware experiment, not a PS3 kernel, scheduler,
full LLE integration, game or hardware conformance run. Blocking and host
failure paths are validated by the native behavior tests below.

## ABI and state

| Item | Representation / contract |
| --- | --- |
| Taskset2 | 128-byte aligned, size 0x2900; TaskInfo at 0x80 with 48-byte stride |
| TasksetAttribute2 | 0x200-byte object; revision/args/priorities/maxContention/name-buffer fields at 0/8/0x10/0x18/0x20 |
| BinInfo | BE ELF EA at 0, context size at 8, zero reserved word at 12, 16-byte LS pattern at 16 |
| CreateTask2WithBinInfo | Seven arguments: taskset, taskId output, BinInfo, argument, context, optional name, zero reserved argument |
| Context | 128-byte aligned for the current SDK path; at least 1024 bytes when present; saved-block capacity is min(122, (size-1024)/2048) |
| LS pattern | Population must fit the saved-block capacity; the first six reserved blocks cannot be requested; absent context stores a zero pattern |
| TaskInfo tags | ELF carries Task2 bit 4; context carries the allocated-block count in its low bits |
| Exit record | 16 bytes at 0x1980 + 16*ID; code at +8, waiter kind at +14, state/ready flag at +15 |
| Lifetime | IDs remain allocated after Task2 exit; consuming Join clears the record and task bits and decrements the unjoined count |
| Destroy | Rejects running/unjoined tasks, closes the object, releases its two LV2 flags and host registration, invalidates WID to 32 |

Join requires a nonnull exit-code output. It accepts completed/aborted records,
or claims one joinable running record. Concurrent or repeated consumers do not
receive a cached result. ABORT leaves the output untouched and still reclaims
the task. A caller using an ID again after its successful Join addresses the
new task if that numeric ID has since been reallocated; it is not a generation
handle. One consumer owns a pending Join, so a blocked older consumer cannot
accidentally attach to a reused ID.

The 32-bit guest backing checks, strict complete ELF table/segment validation
and host failure errors are emulator safety requirements. A missing registered
lift returns NOSYS, host allocation failure NOMEM, invalid ELF NOEXEC, and host
worker submission failure AGAIN. These host-specific mappings are explicit;
firmware has no native-thread-creation or missing-lift equivalent.
CreateTask2 decodes its optional TaskAttribute2 and shares the same validated
transaction as CreateTask2WithBinInfo; it never falls through legacy Task1
global initialization. Registered images may declare a variable data area
using the existing masked-image registry. Lookup honors that declaration and
loads the caller's actual bytes; changes outside the declared area still miss.

## Transaction and synchronization

Taskset2 construction owns its resources transactionally. Failure to allocate
either event flag releases any earlier flag, unregisters the object and
restores its original guest bytes. No fixed-size Taskset2 registration table
silently drops later objects. Re-creating an active address returns BUSY.

Task creation validates inputs before publication. The explicit dispatch job
holds taskset/ID, a loaded private LS and a resolved lifted entry before thread
submission succeeds. Missing lift, allocation, ELF-load and submission failures
restore the reserved slot, TaskInfo, exit record, task count and name bytes;
the caller's ID output remains untouched. The prepared Task2 path does not use
the legacy global handoff or persistent-LS cache. The existing opt-in thread
pool may submit these same owned jobs; its policy is unchanged.

A host lifetime mutex serializes object creation, task publication, Join
consumption and destruction. Lock order is lifetime -> guest lock-line -> Join
waiter mutex. No wait holds either outer lock. Join registers a scoped coherence
watch and latches notifications under its waiter mutex, including publications
between the predicate check and the condition wait. There is no timeout, Sleep
poll or busy-spin Join. Removal finishes before the waiter is destroyed.

Worker storage is released before final completion publication. A PPU Join
also checks actual host retirement before freeing an ID, so an early coherent
guest completion store cannot let Destroy or a new task overtake the old host
worker. Exit publication preserves the waiter claim, invalidates reservations,
and routes the PPU event-flag or SPU task-signal notification encoded in the
record. Guest-created pending tasks use the same checked dispatch; an
unexecutable submission publishes ABORT instead of leaving Join stuck.
An execution-scoped coherence watch remembers guest completion and subsequent
record consumption/reuse. Retirement preserves an already published code or
ABORT, and cannot clear a replacement task's ready bits or exit record. The
replacement is dispatched after the old host execution retires. Legacy Task1
publication in a Taskset2 reserves host execution before exposing ready bits.

## Validation and scope

`python tools/test_spurs_task2.py` uses real HLE, BE layout/PM context, async
workers, ELF loading, coherence and LV2 event-flag implementations. Synthetic
lifted leaves and unrelated policy/scheduler setup are fixtures. Fault injection
changes allocation/submission boundaries only in disposable compiled source.

Coverage includes concurrent explicit identities and arguments; nonzero exit
codes; exit before Join and in the check-to-wait gap; competing Join consumers;
coherent-store/spurious wakes; output snapshots and reservation invalidation;
all 128 live IDs, exhaustion and recycling; every creation rollback boundary;
512-byte Attribute2 and name/context packing; guest-created tasks, SPU waiter
routing and aborted dispatch; 40 full object lifecycles and 40 simultaneously
registered tasksets with real LV2 flags. The legacy ELF scheduling fixture keeps
all its assertions (154 checks).
Deterministic early-completion tests cover a blocked PPU Join, preserved guest
exit code, SPU-side ID reuse before host retirement and Task1 publication.
Both Task2 creation APIs exercise rollback, and a masked-image leaf verifies
that its parameter reaches LS unchanged while an undeclared change is rejected.

`--negative-control wake` must stall when the wake latch is removed;
`--negative-control identity` must fail when dispatch uses the old global
identity. POSIX `--sanitize` enables ASan/UBSan.
`--negative-control retirement` must fail when guest completion tracking is
removed. The test also runs with the
existing `PS3RECOMP_SPU_TASK_POOL=1` mode; this is a correctness check, not a
performance change. Every non-Vulkan fork workflow runs the behavior fixture.

This completes the #786 direct-backend lifecycle work; it does not implement
the entire SPURS workload-policy scheduler, all other Task2 APIs, firmware LLE,
legacy pre-2.8 SDK alignment behavior or every title's guest task library.
Taskset2 uses the existing HLE owner/workload representation rather than running
a firmware workload. No #673 work, old experimental bundle or framerate
optimization is included. CI proves the tested host implementations, not full
firmware or game compatibility.

## Integration order

This branch incorporates the unchanged #848 head
`98f536f355ee2a430861cffd4659c8f503d3c281`. Its explicit-identity legacy
CreateTask call is retained; the shared dispatch declaration and implementation
are defined once, with the Task2 checked-dispatch path preserved. Integrate
#848 before #786. The separate #883 owner-routing and #884 queue-incarnation
proposals build on this lifecycle work and require their own combined tests;
they are not part of the #786-only patch.


## Owner integration (#883)

This owner branch includes #848 and #786, followed by #883 owner routing.
Prepared Task2 jobs capture the Taskset owner before submission, using the
same bounded read as legacy jobs. Each worker passes that captured owner
through `spu_run_opts` into its SPU context. Resolving the textual conflicts
alone left the new Task2 job owner zero; the combined regression reproduces
that failure before the fix.

The Task2 fixture now runs two real concurrent HLE-created tasks with distinct
owners sharing one static port number. Production mailbox delivery and actual
LV2 queues verify that each event reaches its own queue and both Join results
remain correct. Unrelated non-SPURS group lookups are aborting stubs. The
`--negative-control owner` run removes only the prepared-job owner capture
and must fail at the context-owner assertion. Existing owner dispatch, 18
routing cases and 154 ELF assertions remain in place. This verifies the
cross-PR behavior without claiming full firmware execution.


## Queue integration (#884)

This queue branch includes #848 -> #786 -> #883, then #884. Its real mailbox
regression uses incarnation-checked queue bindings, so the Task2 owner tests
and the existing destroy/reuse/rebind/finalize cases run together. No stale
queue ID is intentionally rebound to another instance, and the Task2 LV2
flag teardown remains separate from event-queue ownership.
