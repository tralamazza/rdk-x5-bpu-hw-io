# Lean-ring read path

The read path uses a single-reader slot protected by `x5_lean.lock` instead of
serializing the whole `read()` with a mutex:

- empty reads never claim the slot; the slot covers snapshot/copy/commit only;
- a blocking reader releases the slot while waiting for data;
- the slot is released in the same critical section as commit or error cleanup;
- `poll()` does not report data while another reader holds the copy slot;
- the session generation is rechecked before commit, so a detach/re-attach
  during `copy_to_user()` cannot consume records from the new session.

`formal/LeanRing.tla` models this protocol.

## Measurement

`tests/lean_read_bench.c` performs 1,000,000 empty `O_NONBLOCK` reads per run
after 1,000 warm-up reads on an idle RDK X5 (kernel 6.1.83); every read returned
`EAGAIN`. Two A/B rounds:

| Module | Round 1 mean (ns/read) | Round 2 mean (ns/read) |
|---|---:|---:|
| `4C7F…` (global read mutex) | 683.04 | 687.28 |
| `B6A8…` (reader slot) | 610.31 | 614.24 |
| Change | -72.73 (-10.6%) | -73.04 (-10.6%) |

This measures empty-read locking/syscall overhead, not inference throughput.
The same A/B through `rdk-x5-bpu-runtime`'s `ring-bench empty` measured ~688
ns/read (mutex) vs ~617 ns/read (slot). On that runtime branch
(`lean-ring-target`), `ring-bench wake 4`, `replay` and `model-app --bench 20`
also pass on both modules; `model-app` e2e (~10.10 ms) and submit+wait (~5.96
ms) are unchanged within noise, since its blocking wait uses `poll` plus one
valid read per completion rather than empty nonblocking reads.
