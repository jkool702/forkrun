# Track 1 — DPL scanner commit-loop wedge

**Disposition: [PASS]**

## 1. Reproduction (pre-fix)

Exact wedged cell shape (G8 discard tier): Python-locked
`map(discard_fn returning None, W1-large 10 GiB, nodes="@4",
workers=14, dpl=True, dpl_q="2097152", order="index")`.

Observed rate: **7 wedges in ~57 reps** (~12%/rep, ~1.7 s/rep),
plus 1/5 in the G8 tier itself. Each wedge is permanent (survives
>90 s; twice-sampled identical state).

## 2. Live state capture (two independent wedges)

Per-node shared state read from a wedged scanner's memory
(offsets from a probe TU including `forkrun_ring.c`):

Capture A (node2 wedged):
```
node0: scanclaim=5119 read=43545 write=43545 waiters=0 fin=1
node1: scanclaim=5115 read=45280 write=45280 waiters=0 fin=1
node2: scanclaim=4054 read=28960 write=29056 waiters=3 fin=0   <- wedged
node3: scanclaim=5120 read=46209 write=46209 waiters=0 fin=1
```
Capture B (node1 wedged): same shape, `scanclaim=801`,
`read=6272 write=6368` (again write−read = 96), other nodes
advanced toward ~2848 majors at capture time and progressing.

Stacks: wedged scanner in `usleep(100)` (the
`UNIFIED_SCANNER_FLUSH` wait loop); that node's workers spinning
in `fr_py_claim` at the `read` in `fr_py_claim_wait_poll`'s drain
(PC `fr_py_claim+0x360`, disassembly-verified).

`strace -y` on a wedged pair:
- scanner: `write(23<eventfd>, "\3\0...", 8)` repeatedly
  (value = `active_waiters` = 3, once per flush-wait iteration);
- workers: `read(23<eventfd>, "\1\0...", 8) = 8` continuously,
  **312,827 reads in 6 s with no poll and no EAGAIN**.

`/proc/<worker>/fdinfo/23` (that node's `evfd_data_arr`):
**`eventfd-count: f6cd861a` = 4,140,664,346**, semaphore mode.
Healthy nodes: count 0.

Rate arithmetic excludes accumulation (scanner writes +3..4 tokens
per ~100 µs ≈ 40k/s; reaching 4.1e9 would take ~28 h of a 20 s run).
The only consistent writer is a **single write of ~0xFFFFFFFF
tokens**.

## 3. Root cause

1. `evfd_data_arr[N]` is `EFD_SEMAPHORE|EFD_NONBLOCK`. The scanner
   commits wake tokens with `v = active_waiters`
   (`UNIFIED_ADAPTIVE_COMMIT`, forkrun_ring.c:3888ff).
2. `active_waiters` is one `uint32_t` shared by two writers: the
   shim's popcount mirror (`_shim.c`, CAS-recomputed) and the
   engine's overshoot path (`fetch_add` at ring.c:6370;
   `cleanup_waiter_state` at ring.c:1955 does a **guarded**
   `if (load > 0) fetch_sub` — check-then-act across processes).
   Two workers' cleanups racing on value 1 (each loads 1, both
   subtract), or a mirror store-to-zero interleaved with engine
   adds/subs, wraps the gauge to `0xFFFFFFFF`. The guard makes it
   rare, not impossible; mirror recompute repairs it at the next
   shim transition.
3. The scanner's next commit writes `v = 0xFFFFFFFF` in one
   `sys_write`: the eventfd counter jumps by ~4.29e9 (observed
   4,140,664,346 after partial drain).
4. Shim `fr_py_claim_wait_poll` drained with
   `while (sys_read(...) > 0)`. On a semaphore eventfd each read
   returns 1 and decrements by 1, so the worker must read ~4e9
   tokens before EAGAIN — effectively permanent. The worker never
   returns to `do_lockfree_claim`, `read_idx` freezes **below**
   the scanner's chunk bound (`chunk_bounds[cb_head − shield]`),
   the flush-wait predicate `limit_chunks` stays true, the scanner
   never advances `scan_claim_major`, and the DPL producer blocks
   on the F-NUMA1 pin (`publish = scan_claim + 2048`) — the full
   G8 snapshot, including why only the Python frontend wedges
   (engine/Bash claim drains read **once** per wake) and why the
   producer, scanner, and workers all present frozen.
5. Distinct from G7A (over-claim `Qn<0` deny): that fix is in the
   producer admission predicate and held throughout (20/20 G7A
   soak below).

Smallest violated invariant: **a wake-hint eventfd drain must be
bounded** — consumers may not drain-to-empty a semaphore counter
whose magnitude a buggy/racy producer gauge can inflate without
bound. The engine's own overshoot drain already reads once.

## 4. Fix (shim-only; frozen files untouched)

`python/forkrun/_shim.c`, `fr_py_claim_wait_poll`: consume **one**
token per eventfd per wake (single `sys_read` for data and EOF),
matching the engine overshoot drain. Poll re-wakes immediately if
the counter is still nonzero, so no wakeup is lost; authoritative
state is rechecked by the caller on every cycle.

Residual (documented, out of scope at the time): the
`active_waiters` underflow race itself lives in frozen
`forkrun_ring.c` (`cleanup_waiter_state`, ring.c:1955). Proposed
minimal frozen follow-up: make the decrement an atomic CAS loop
(load; if 0 stop; CAS(v→v−1)) so it can never wrap. With bounded
drains everywhere the underflow is now harmless (one inflated
token deposit; mirror repairs the gauge at the next transition),
so this is a hardening item, not a liveness requirement.

**UPDATE 2026-12-20 (R5-18, review-5 P2): the CAS follow-up has
landed.** `cleanup_waiter_state()` in `forkrun_ring.c` now uses
exactly the loop proposed above (SEQ_CST CAS, zero-guarded on every
retry). Necessity is the measured wrap in §2–3 above: the guarded
load-then-subtract across two processes is what produced the
`0xFFFFFFFF` token deposit. The shim popcount mirror remains a
competing writer on the Python path and still repairs transients;
the CAS ensures the engine writer can never create the wrap.
Regression coverage: `test_dpl_scanner_wedge` (this file's cell),
`test_recovery_adversarial` (waiter-gauge accounting). See
`EXTERNAL_REVIEW5_RESPONSE_20261220.md` R5-18.

## 5. Validation

- **Reproduction loop** (throwaway harness, exact cell shape):
  pre-fix 7 wedges/~57 reps; post-fix **40/40 clean**.
- **Discrimination**: swapping the pre-fix substrate back in
  wedges the new regression test on **rep 1**; fixed substrate
  passes 30/30. Substrate hashes verified at each swap
  (pre `1eb8d2c6…`, post `32ba581f…`, canonical rebuild).
- **Regression test** `python/tests/test_dpl_scanner_wedge.py`:
  30 subprocess reps of the wedged cell (10 GiB tmp corpus,
  per-rep timeout + process-group kill — a wedge fails, never
  hangs the suite) + ordered byte-exact companion. Passes post-fix.
- **G7A regression**: `UNIT_TESTS/g7a_soak.py` 20/20 PASS against
  freshly built G6 crashpoint artifacts (built from current
  sources; anchors matched), no leaked processes.
- **Claim-path suites**: test_cleanroom_numa (30), test_cleanroom
  (79), test_dpl_frontend_parity (8), test_numa_recovery (8),
  test_exactly_once (9) — all OK.
- EOF/drain + exactness: ordered echo companion in the new test
  is byte-exact; drain ordering untouched (fix is in the worker
  wait path only). Timeout cleanup verified by the soak harness
  pattern (killpg per rep; g7a soak leaked=[]).

Gate: reproduced ✓, root cause documented ✓, fix narrow
(one drain bound, shim-only) ✓, regression fails pre-fix /
passes post-fix ✓, saturated soak ✓, G7A intact ✓.
