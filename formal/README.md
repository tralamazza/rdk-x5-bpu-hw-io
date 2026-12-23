# Lean-ring formal model

`LeanRing.tla` is a finite TLA+ model of the lean-ring protocol in
`src/bpu_hw_io_x5.c`: session ownership/attach/detach/generation, completion
queue capacity and `outstanding`, two readers sharing the owner fd
(`idle`/`waitData`/`waitSlot`/`copying`), slot snapshot/commit, stale-session
commit rejection, copy failure, and wake transitions. Nonblocking/error early
returns change no shared state and are covered by implicit TLA stuttering.

The model uses `Depth = 2`, `MaxRead = 2`, `GenLimit = 4`. It assumes sequential
consistency and one completion per reserved signaled task
(`outstanding > Len(queue)`); CPU memory ordering, `copy_to_user()` sleep
behavior, liveness/wake-call verification, hardware timing/registers and the
queue-full overrun failsafe are outside its scope.

Run from the repository root with WarpSpec:

```sh
make formal-check
```

`WARPSPEC_BIN` selects the binary; `WARPSPEC_BACKEND=jit` requires the Cranelift
JIT. CI uses the checksum-pinned WarpSpec v0.4.0 Linux binary. Cross-check with
TLC2 via `TLA2TOOLS_JAR`:

```sh
java -jar "$TLA2TOOLS_JAR" -config formal/LeanRing.cfg formal/LeanRing.tla
```

`LeanRing.cfg` checks `TypeOK`, `CapacityOK`, `OwnerOK`, `QueueGenOK`, `SlotOK`,
`WaitGenOK` and temporal properties `NoLostOnFault`, `NoStaleCommit`,
`ReadCommitOK`.

## Validation

WarpSpec 0.4.0 (interpreter and Cranelift JIT) and TLC2 (2026.12.16 build)
report 5,213 generated states, 659 distinct states, depth 13, no errors.
Temporary mutations that consume on `CopyFail`, commit on a stale
`CopySucceed`, or leave the slot held on `CopyFail` are rejected, so the
fault/loss, stale-commit and slot invariants are non-vacuous.

Results apply to this finite sequential model, not the hardware, the complete C
implementation, or weak-memory reordering.
