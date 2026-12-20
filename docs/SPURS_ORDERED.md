# Ordered SPURS job chains

This experimental path targets statically lifted jobs on x64 Windows with clang-cl. The default build retains the serial walker. Only use lookahead with audited programs, stable code and descriptors, and a single producer appending to an END-terminated command stream. Keep chain registration and teardown serialized with producer use. The worker pool, profile table and watch storage live for the process lifetime.

## Configuration

Define `PS3RECOMP_PPU_STORE_OBSERVER` in the runtime and PPU loader. It disables inline stores that would bypass the callback. The callback runs before VM_WRITE_COH writes, outside the reservation lock. It does not cover arbitrary writes through raw host pointers. The per-thread page table is a negative filter. Aliasing pages still require a range check.

Define `PS3RECOMP_SPURS_ORDERED` consistently for the runtime, loader and lifted translation units. This enables the Windows walker pool, local-store banks and channel instrumentation. Link Synchronization.lib. Set the following environment variables before starting guest threads.

- `SPURS_DMA_WATCH=1` installs the store observer at chain registration. This mode owns the observer slot. Only the producing thread watches input lifetimes. A blocked write waits for a matching generation, chain idle or a bounded timeout. A timeout disables the watch and permits the write, so the watch cannot substitute for guest synchronization.
- `SPURS_ORDERED_AUTO=1` enables profiling. Leave `SPU_LOCKSTEP` unset. Both the watch and a qualified profile are needed for lookahead.
- `PS3RECOMP_SPURS_RECORD_LAYOUT` is a compile definition for a specific counted output convention. Enable only when the second user word is the count and each input record starts with its output address. The ordinary in/out layout needs no such definition.
- `PS3RECOMP_SPURS_TRACK_LS` is a separate compile definition for sparse clearing. It requires every linked image to use instrumented stores and channel hooks. Leave it off for direct LS writes. `PS3RECOMP_SPURS_VERIFY_LS` checks cleared bytes in diagnostic builds.

## Scheduling contract

A descriptor describes a bounded access set. The parser rejects unsupported sizes, indirect ranges, unsafe aliases and out-of-bounds transfers. A profile needs 32 consecutive complete samples of the same program bytes. Sampling cannot prove the behavior of unseen control-flow paths. Jobs with host callbacks or external effects outside the instrumented channel path must stay serial.

One walker owns a batch. It compares every candidate with the leader and earlier candidates, including read-only cache inputs and metadata. Workers snapshot inputs and must obtain an ordered permit before publishing effects. A cancelled worker invalidates the suffix. The walker advances only by the successful prefix. Counted PUTs can be buffered until validation. The dispatcher also checks program bytes, command, descriptor, profile states and input contents at the permit boundary. A mismatch after a grant can disable subsequent speculation but cannot undo a published write.

Timing is a negative scheduling hint. Short jobs may remain serial. The D3D12 hooks measure render overlap and can adjust thread affinity on a matching six-core SMT topology with an unrestricted process mask. The hooks do not establish DMA safety.

## Tests

Configure with PS3RECOMP_BUILD_TESTS enabled. Run ppu_store_filter, dma_ranges and spurs_mixed_dma. Windows clang builds also provide spurs_ordered, which exercises qualification, rejected layouts, ordered publication and cancellation across four lanes. These tests use synthetic input and require no title assets.
