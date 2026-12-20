# Bimodality root-cause: reactor 100ms quantum quantization (2026-12-18)

## Observation

`discard-pylocked-w1-medium-dpl-zc-n4-w14-q2M` (256MiB, w14) reps
across the Dec-14 and Dec-18 dress runs split cleanly into two
clusters: ~1600 MB/s (elapsed ~165-171ms) and ~3600-3850 MB/s
(elapsed ~70-76ms). Same cell, same attestation either way
(128 splice chunks, 0 fallbacks, same Q). The median-of-5 flips
depending on whether 3-of-5 land in the fast cluster — producing
spurious ±138% "deltas" between runs (Dec 18 interim report).

## Evidence the split is downstream of ingest, not ingest itself

Per-node `input_ns` sums are ~180-198ms in BOTH clusters (ingest
threads overlapped, so this is thread-time, constant across modes).
Claim counts identical-ish (25-47/node, mode-independent). The
~95ms elapsed delta is therefore outside materialization: startup
gating / supervision rounds / collect quiescence.

## The quantum

`reactor_loop(..., poll_timeout=0.1)` (`python/forkrun/_reactor.py:1099`).
The loop's select uses `poll_timeout` unless the previous round
drained results (adaptive idle, line 1167-1169). Worker *birth* is
gated upstream of this (readiness/backlog ramp waits in the fork
path), and final quiescence (all helpers done + drain audit) is
only evaluated at round boundaries. A run whose critical path
finishes just inside one quantum (~70ms: fork ramp + scan + work +
collect) reports ~70ms; a run that slips past a round boundary
waits a full extra ~100ms quantum and reports ~165-175ms. Nothing
runs slower in between — hence the empty 130-150ms band.

Histogram of all short (<300ms) measured reps across both dress
runs (n=354): clusters at 50-95ms and 155-180ms, near-empty
100-150ms — the signature is global, not cell-specific.

## Why this matters beyond this cell

- Any cell whose true runtime is ~50-250ms measures in quanta, not
  continuously. Median-of-5 then reports whichever side of the
  boundary 3 reps landed on — bimodal flips of ±100% are expected
  noise, and MAD bands will (correctly) show disjoint modes.
- This is the same family as the recorded "first-result latency is
  BIMODAL (0.014s or 0.15-0.40s — the reactor's poll quanta)"
  finding from the notification-pipe work. One mechanism, many
  symptoms.
- The rental manifest's `large` cells (10GiB, multi-second) are
  ~20-50 quanta long; quantization error there is ≤5% and shrinks
  with size. The dress rehearsal's `medium` compression maximizes
  the artifact. **Rental headline numbers are not meaningfully
  affected; dress/medium comparisons must use mode-aware statistics
  (report both cluster medians, or use min-of-reps for short cells)
  instead of plain medians.**

## Options (not implemented; rental is unaffected)

1. Reduce `poll_timeout` adaptively near quiescence (e.g. 10ms once
   all workers are born) — small supervision-latency win, some CPU.
2. Event-driven wakeup for the final gate (death pipes already are;
   the quantum survives in the readiness ramp, which deliberately
   sleeps — see MEMORY.md backlog-floor history; changing it risks
   the 96-worker spin regression that motivated it).
3. Measurement-side only: treat <300ms cells' medians as
   quantum-quantized in analysis (compare_dress.py already flags
   MAD-disjoint cells; add explicit bimodality detection).

Recommendation: (3) for analysis hygiene now; (1) only if a
post-rental latency profile justifies touching the reactor.

## RESOLVED 2026-12-19: shim drained the EOF eventfd (EOF_PROTOCOL §2 violation)

The mechanism above (quiescence discovery latency) was real but
secondary — fixing it (V1 helper wake-only enrollment) did NOT
collapse the bimodality (A/B: 10-12/20 slow remained). Full
instrumentation (LD_PRELOAD poll logging + temporary C debug
prints of scanner_finished/worker-EOF timestamps + worker-side
claim/complete tracing) isolated the true mechanism:

- Scanners finish promptly (all 4 nodes within ~0.3ms) and blast
  `evfd_eof_arr[node]` (non-semaphore, write-once).
- First worker to wake returns EOF instantly. Siblings wait a
  full 100ms poll quantum (native poll trace: `dur=100ms rev=0`
  on all three fds), then exit on the state recheck.
- Cause: `fr_py_claim_wait_poll` in `python/forkrun/_shim.c`
  **read the EOF eventfd** to "drain hints" — one read drains a
  non-semaphore eventfd fully, consuming the terminal broadcast
  for every sibling. The engine's own claim path never reads it
  (EOF_PROTOCOL §2: polled but never read). The Python shim's
  mirrored wait helper violated §2 in exactly the way the
  protocol exists to prevent.

Fix: never read `pfds[2]` in `fr_py_claim_wait_poll` (data-evfd
bounded drain retained — semaphore tokens are per-waiter and
correct). A/B on the bimodal cell, 20 trials: slow mode 10-12/20
→ **0/20**, median 165.7ms → 73.3ms, max 172ms → 85ms. Suites:
DPL 29 OK, streaming 55 OK, soak 400/400. The V1 helper-enrollment
change is retained (conformant, closes round-cadence discovery
for helper deaths) but was not the bimodality mechanism.

Lesson: the shim mirrors engine wait logic, and a mirrored copy
drifted from the original on exactly the detail that mattered
(read vs never-read). The engine's `do_lockfree_claim` was the
authoritative implementation all along; the shim helper is a
second implementation of the same wait — SSoT applies to waits
too.

## Update 2026-12-18 (evening): mechanism isolated + EOF_PROTOCOL fix chosen

Instrumented probes (runner-identical subprocess shape) localized
the lost ~95ms precisely: after the last worker death (~60ms), the
reactor loop's select at `_reactor.py:1167` sleeps the full
`poll_timeout` and returns `readable=1` only at the deadline —
the loop is waiting for *pipeline quiescence* (`_pipeline_quiescent`:
ingest clean + all indexers + all scanners classified), which is
only evaluated by the per-round `service()` hook. If that
evaluation happens a few ms before the last scanner exits, the
next select has nothing readable (worker death pipes already
consumed) and pays a full quantum to rediscover quiescence.
Worker birth is NOT quantized this way (fork at ~6-9ms, reactor
entry ~17ms in both modes); batch counts are identical across
modes (128 chunks) — the batch-size feedback theory does not
survive the data (discard payloads have no batch-size return path
anyway).

**Chosen fix (owner-suggested, EOF_PROTOCOL-shaped):** route the
helper death pipes (`ingest_death`, `indexer_deaths[]`,
`scanner_deaths[]`) into the reactor select set as wake-only fds
via the existing `ExtraWatch` mechanism. They already are
write-once/never-read-by-the-reactor EOF signals (POLLHUP at exit;
sole reader remains `check_scanner_death` classification in
`service()`); including them makes quiescence discovery
event-driven with zero new fds. Disarm each on classification
(it closes the fd already). This is the same shape that fixed the
C-drain 100ms park (WO-PY-CDRAIN-REACTOR-WAKEUP-1). Alternative
considered: quiescence eventfd written by the parent when C1 first
holds — equivalent effect, more moving parts.

Status: queued behind the Dec-18 dress rerun (don't perturb the
in-flight comparison); A/B on the bimodal cell first (expectation:
slow mode collapses into fast), then land.
