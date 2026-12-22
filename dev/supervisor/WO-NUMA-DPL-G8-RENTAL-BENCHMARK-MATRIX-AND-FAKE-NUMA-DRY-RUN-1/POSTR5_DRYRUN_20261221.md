# Post-R5 i9 dry run (Dec 21 vs Dec 18 dress) — 2026-12-21

Production-section rerun at HEAD `67309b40` (post-R5 + gauntlet),
same manifest/seed/transform as the Dec 18 dress rerun
(`diag/rerun_dress2.sh`: `/tmp/opencode/dress2-manifest.json`,
`--section production --seed 20261210`). Stage0 section intentionally
skipped (binaries unchanged; Dec 18 report flagged-not-chased).

**Results:** `results-m1-postr5/` (full run) + `results-m1-postr5/fixsubset-*.jsonl`
(failing-cell rerun after fixes, below).

## Integrity: 198 failures found, root-caused, fixed, rerun clean

The full run initially reported **198 integrity failures** (all
`exit_status=1`, fast-fail) across 40 cells. Two distinct causes,
both regressions from the R5 rounds that unit tests missed:

1. **`dpl_q=''` sentinel (173 rows, python-locked/stream).**
   Harness drivers transport `dpl_q=''` ("engine default") for every
   non-DPL cell. R5-11's Q-domain validation rejected the empty
   string. Fix: `''` canonicalizes to `None` in
   `_dpl_cfg_from_kwargs`. Regression test: `test_dpl_q_sentinel.py`.
2. **R5-15 fail-closed Q guard (20 bash + 5 pylocked rows).**
   Planned qsweep cells use Q=4MiB and Q=16MiB, both above
   `FR_MINOR_MASK*min_batch_sz` at min_batch=1. Production ingest
   **clamps**; DPL failed closed. Fix: DPL now clamps identically
   (production parity), frontends accept attested == clamp boundary
   (`attested % FR_MINOR_MASK == 0` below request). Regression test:
   `test_dpl_q_sentinel.py::test_oversize_q_clamps_and_stays_exact`.

Fix-subset rerun of exactly those 40 cells: **198/198 rows pass
integrity**, exit 0. Merged view (fixsubset supersedes): **0
integrity-failing cells**.

## Delta vs Dec 18 (185 common production cells, merged)

- **Median +3.6%**, p10 −6.5%, p90 +49.3%. 58 cells |Δ|>10%.
- **plugin-pylocked** (n=20): median +5.5%. **prod-pylocked** (n=16):
  +2.1%. **bash all** (n=68): +0.4% median. No production-path
  regression attributable to the R5 rounds on integrity-clean cells.
- **Bimodality fix verified at scale**: the pylocked discard-DPL
  family that Dec 18 caught in slow-mode medians (~1600 MB/s, reps
  split [1589,3527,...]) now runs consistently fast-mode
  (~3100–3850 MB/s, +100–128% vs Dec 18 medians; Dec 14's own fast
  reps were ~3500). This is the `0ef4a95d` shim EOF-drain fix
  landing, as the Dec 18 report predicted.
- **Bash discard-DPL −62% is environmental, proven**: cells read
  1240 MB/s on Dec 18 (tight) and 473–519 MB/s today (tight).
  Bisect chain: (a) standalone exact-harness-shape A/B, Dec 18
  complete `frun.bash` vs current: identical wall (0.365s both);
  (b) H1 window disabled (W=2^20 test build): identical times —
  window exonerated; (c) **Dec 18 code+blobs through today's
  harness: 519 MB/s** — the Dec 18 artifact itself runs slow in
  today's harness context. Conclusion: machine/context drift
  between Dec 18 night and Dec 21 (13-day uptime box, desktop +
  concurrent sessions), not a code regression. Flagged for the
  rental: expect harness-context sensitivity of this class; the
  rental box's own baseline must be taken in-rental (it is, per
  runbook Tier-0/1), not imported from i9.`
- **H1 window note**: Bash discard peaks saturated the bare
  `gn*L+executors` formula (peak 21 vs W=20) — healthy depth, not
  stalls. W now carries headroom (`gn*(L+2) + 2*executors + 4`);
  the W=∞ experiment shows the window mechanism itself costs
  nothing measurable standalone. `max_read_ahead_claims` in every
  report row makes this observable in-rental.

## Verdict

Post-R5 HEAD is performance-neutral on integrity-clean cells
(median +3.6% is within this repo's cross-day noise rules; the
positive skew is the explained bimodality fix), integrity-perfect
after the two harness-compat fixes, and the one dramatic negative
family is proven environmental. The dry run did its job: it caught
two real regressions (both would have hit the rental harness) that
the unit suite missed. No further pre-rental i9 baseline is needed;
this run *is* the baseline (modulo the bash-discard harness-context
effect, which the rental measures in-situ regardless).
