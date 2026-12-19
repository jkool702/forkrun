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
