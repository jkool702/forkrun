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

## Addendum (2026-12-21 evening) — zombie processes were the environment

Owner killed several zombied forkrun processes left running in the
background on this box. Rerunning the four Bash discard-DPL cells
plus a pylocked control through the harness on the cleaned box:

- discard-bash-...-dpl-blind-n4: **1239 MB/s** (was 473 today,
  1241 Dec 18) -- restored to Dec 18 level, tight reps.
- discard-bash-...-dpl-n4: **1240 MB/s** (was 519 today).
- discard-bash-...-dpl-n2 / -blind-n2: ~1240 MB/s (was 519-575).
- discard-pylocked-...-dpl-n4 (control): ~3850 MB/s, consistent
  with the clean fast mode seen in the full rerun.

The "-62% environmental" verdict above is thus upgraded from
inference to demonstrated cause: leftover zombied forkrun
processes from earlier interactive test sessions were depressing
harness-context Bash DPL cells (standalone shapes were unaffected
enough to mask it). No code change was involved at any point --
Dec 18 code through today's harness also reproduced the slow
numbers while zombies lived. Clean-box results:
`results-m1-postr5/bashdiscard-clean-runs.jsonl`.

Lesson for the rental babysitter (already in runbook spirit, now
measured): audit/kill leftover forkrun processes before each
phase; a single-digit-%CPU zombie set cost >2x on some cells.

## Addendum 2026-12-22 — clean-box full rerun (supersedes Dec 21 absolutes)

Full production rerun on the cleaned box (zombies killed by owner;
pre-flight: load 0.07, zero forkrun processes), same
manifest/seed, HEAD `283955a7`. Results: `results-m1-postr5clean/`.

- **Integrity: 0 failures** (1307 rows). The two R5 regressions
  stay fixed (no `dpl_q=''` or Q-clamp failures recur).
- **Vs Dec 18 (185 common cells): median +3.3%**, p10 −4.3%,
  p90 +51.0% (positive skew = bimodality-fix family). plugin-
  pylocked +5.8%, prod-pylocked +2.9%, bash-all +0.3% medians.
  No production regression.
- **Zombie effect, sized**: clean-vs-contaminated-Dec21 median
  −0.6% overall, but **Bash discard-DPL +150%** (473→1240 MB/s,
  i.e. zombies cost 2.5x there) while bash-all otherwise −0.2%.
  The zombies taxed almost exclusively the pure ingest/dispatch
  ceiling cells (discard `:` payload), which is why standalone
  shapes with output work masked it. (The apparent prod-pylocked
  "−71%" in dirty-vs-clean medians is an artifact of fast-fail
  inflated Bps in the contaminated run's failed rows, not a
  slowdown.)
- **Blind/aware (39 pairs, clean): median ratio 0.992**, range
  0.848–1.175; Bash discard pairs exactly 1.000. The placement
  machinery remains throughput-free on UMA hardware, now on
  uncontaminated absolutes.

**This clean run is the pre-rental i9 baseline.** The contaminated
Dec 21 numbers (`results-m1-postr5/`) remain as documented
evidence of the zombie effect size.

## Addendum 2026-12-22 — pipe-input baseline + W1-large file/pipe scoring + headline resilience

**Runs** (clean box, pre-flight audited; all integrity-clean):
pipe main (dress3, 1022 measured rows, 0 failures) + pipe
supplement (74→49 trimmed large cells, 0 failures) + file large
set (64 discard/plugin cells, 0 failures). Results:
`results-m1-postr5pipe/`, `results-m1-postr5large-file/`.

**Pipe resize catch**: DPL entry never resized a FIFO input pipe
(legacy ingest does); Bash pipeline DPL cells ran at 64 KiB until
the parity fix (`9717e64e`, with regression test). Harness Python
producer and legacy paths already resized to 1 MiB.

**Pipe vs file (209 common cells, median pipe/file):**
work cells ≈ parity (medium 1.00, p2g 0.98); large work cells
0.79–0.84 (producer-bound at sustained 10 GiB); discard ceilings
0.56–0.85 at every size (turn serialization + producer handshake
is the ceiling tax; UMA splice path least affected, 0.965).

**DPL-vs-DZC hypothesis ("DPL for files, DZC for pipes"): NOT
supported on this host at any size.** Within-input DZC/DPL medians:
pipe — medium 0.84, p2g 1.01, large 0.79; file — medium 0.89,
p2g 0.99, large 0.84. Direct single-splice never beats plain
read+pwrite except at p2g parity (payload-bound shapes hide
transfer). The turn-held splice loop (~2.1–2.8 GB/s ceiling)
caps below `read_claim` (~2.6–3.8 GB/s) on discard shapes.

**Dec-14 matrix rerun at HEAD** (`run_pipe_dzc_matrix.py` verbatim,
thread-fed 1 GiB): DZC now **loses 8/8 pairings** (ratios
0.92–0.95) where double-splice won 7/8 (+4…+9%) on Dec 14.
Absolutes are era-comparable (~1022–1534 MB/s both eras), so this
is a same-shape regression attributable to the direct-splice
change (landed review-4) and/or intervening R5-era wait changes —
not producer shape (identical script) and not `cat` (absolutes
here are thread-fed exactly as Dec 14). **Recommendation for
rental**: keep both rungs behind flags (already the case);
default plain DPL for both input types on current evidence;
revisit only if rental Tier-2 pipe cells (real NUMA, different
producer) contradict. Investigating a direct-vs-double-splice
A/B toggle is optional follow-up, not a rental blocker: DZC
remains within ~20% and available opt-in.

**File-large ceilings intact** (the regression scare that
motivated the file run): bash discard DPL n4 **5451 MB/s** today
vs 5318 Dec 14; pylocked **6292 vs 5748**; legacy 4097 vs 4349;
UMA 3554 vs 3740. DPL's file ceiling is unimpaired — the pipe
delta is structural (producer + turn serialization), and the H1
window (peak 38 ≈ W+2 at ceiling shapes) costs nothing measurable
(W=∞ experiment identical).

**Blind/aware**: pipe-large median aware/blind 1.007 (26 pairs);
file pairs 1.000 — placement machinery free, as established.

**Headline resilience** (`test_resilience_headline.py`, 40M lines,
~515 MB, 6 mid-stream SIGKILLs): byte-exact output, max recovery
gap **64 ms**, forkrun clean **732 MB/s** vs killed **393 MB/s**
vs ProcessPool-clean **485 MB/s** (fork context). Forkrun *under
kills* delivers ~81% of a no-recovery pool's clean throughput —
and the pool cannot survive the kills at all. Recovery tax is
~100 ms/kill fixed cost, amortizing to noise at training scale.

**Forward manifest policy** (owner direction): large inputs only
where sustained rates exceed ~1 GB/s (C-plugin/callback work and
discard ceilings); native python/bash modes at medium/p2g are
adequate and far cheaper in wall time (5 s cooldowns dominate
256 MiB cells). Rental time goes to large sustained streams +
fault injection, per updated runbook/babysitter.

## Addendum 2026-12-22 (evening) — pipe rung flip: double-splice primary

Spot-checks at HEAD (Dec-14 matrix shape, thread-fed 1 GiB discard):
direct single-splice 1312/1126 MB/s vs forced double-splice
**1559/1318 MB/s (+19%/+17%)**; claim-sized direct slices identical
to 1 MiB slices (1316/1109) -- slice cap exonerated. Attestation
throughout: direct was genuinely serving (`transfer=splice`,
fallbacks=0), just slower -- leg-1 pipe->pipe steering drains the
producer's pipe at steering speed without a copy handshake, while
direct pays poll+splice_write copy per slice, turn-held.

**Change** (`distributed_pwrite_lazy.c`): pipe ZC rung order flipped
-- double-splice primary (preset `direct_refused` when the private
pair exists), direct single-splice as leg-1-refusal fallback,
transient leg-1 errors retried in-loop, EOF leg-1 breaks cleanly
(no spurious fallback count). Residue-recovery path unchanged.

**Cat-fed harness retest** (W1-large discard ZC cells, `--pipe-input`):
ZC 2755->**4124** (n2), 2831->**4205** (n4), blind-ZC 2842->**4201**,
2761->**4281 MB/s** (+42..+55%), now **beating plain-DPL twins by
+5..11%** in the same run -- consistent with Dec 14's +4..9% at one
third the absolutes. Suites: test_dpl* 36 OK, cleanroom 260 OK.

Updated pipe-default recommendation: **ZC (double-splice-led)
for pipe input, plain DPL for file input** -- the original
hypothesis, with the rung that actually delivers it corrected.
Rental Tier-2 remains the confirming measurement.

## Addendum 2026-12-23 — final pipe baseline at final code (flip + window)

Full production pipe rerun at HEAD `a4f2031b` (dress4, 244 cells,
**0 integrity failures**), superseding the pre-flip/pre-window pipe
numbers above. Results: `results-m1-postr5pipefinal/`.

- **Flip validated at scale**: within-pipe DZC/DPL medians are now
  medium **1.095**, p2g **1.008**, large **1.103** (was 0.84/1.01/
  0.79 with direct-splice primary). Double-splice-led ZC beats
  plain DPL on pipes at medium and large, ties at p2g (payload-bound).
  Discard-large ZC pipe/file rose 0.56 -> 0.82.
- **Window fix is performance-neutral**: final vs pre-window pipe
  median delta **+0.3%** over 223 common cells (ZC-cell gains from
  the flip offset by noise elsewhere; no ceiling regression --
  file-large discard DPL remains 5451/6292 MB/s).
- **Pipe vs file (final code)**: work cells medium 1.00 / p2g 0.96;
  large work 0.85-0.92; discard ceilings 0.58-0.82 (producer +
  turn serialization is structural pipe tax, UMA splice least
  affected at 0.96).
- **Blind/aware (final pipe, 47 pairs): median 0.989** -- placement
  machinery free on UMA hardware, final confirmation.

**Defaults recommendation (updated)**: plain DPL for file input;
double-splice-led ZC for pipe input. Both behind existing flags;
rental Tier-2 confirms on real NUMA. The 2 TiB pipe-stream ceiling
is lifted (windowed indexing, 4096 slots); hours-long pipe streams
run to INT64_MAX bytes. No further i9 dry runs are needed before
the rental -- this + the clean file baseline are the reference set.

## Addendum 2026-12-23 (morning) — throughput vs failure count (MTBF curve)

`test_resilience_mtbf.py` (segment-gated kills on a ~10s baseline
stream, 3.6 GiB, 16 workers, byte-exact hash-verified at every
failure count; respawn cap lifted in-test -- production cap
behaviour is covered by reactor unit tests):

| Failures | Stream MTBF | Stream MB/s | Stream tax | Map MTBF | Map MB/s | Map tax |
|---:|---:|---:|---:|---:|---:|---:|
| 0 (clean) | — | 919 | — | — | 1513 | — |
| 1 | one kill | 853 | +0.91s | — | 1460 | +0.26s |
| 10 | 1.62s | 541 | +8.17s | 0.45s | 1341 | +0.91s |
| 100 | 0.39s | 196 | +43.2s | 0.09s | 816 | +6.07s |
| ProcessPool clean (same input) | — | 285 | — | — | — | — |

(Full 10 GiB fixture both modes, coalescing pump, CRC32 consumers,
deferred SIGKILL respawn. Per-kill recovery: stream ~0.5-1.0s
serialized episodes (classify+fork+replay on the consumer thread;
detection itself ~5ms after the death-wakeable coalesce fix, and
the backoff no longer sleeps the reactor thread) vs map
~0.05-0.42s amortized across 16 workers. Both byte-exact at every
failure count; pool has no recovery at any count.)

**Ordered-stream quantum fix (2026-12-23)**: ordered stream()
through the C orderer measured 369-413 MB/s unprofiled but
1198 MB/s under cProfile -- quantum-size bimodality: the pump
wakes per trickled batch, so per-quantum overhead (fstat+pread+
split+reactor round) dominates on small-record streams.
Consumer pacing makes it worse, not better (sleep probe), so
this is pump-side coalescing, not consumer behaviour. Fix in
_pump_drain's orderer branch: one bounded coalesce wait
(<=5ms, wakeable via signal_r, skipped when records >=128 or
no worker alive) lets the orderer accumulate a bigger prefix
per quantum. Result on W1-large ordered stream: 380 -> 950-1220
MB/s (order=none parity ~1400); first-result latency unchanged
within startup noise; streaming suites 55 OK, MTBF curve
re-verified byte-exact at all failure counts. Note the MTBF
stream arm above is sleep-shaped (clean rate sleep-bound), so
its absolutes predate/do not reflect the coalesce lift.

Recovery episodes serialize at ~1.3s/kill in stream mode (vs
~100ms/kill wall tax in the map-mode headline test): throughput
collapses gracefully under sustained 25 kills/s-equivalent
pressure but **never loses or duplicates a byte** -- at 100
failures the run still completes exact at 29 MB/s. At realistic
training-pipeline MTBF (minutes to hours) the tax is <1%: one
1.3s episode per 10s+ of work, vanishing as streams grow. The
pool comparison is the sharpest form of the claim: forkrun-clean
(357) beats pool-clean (285) on the same input, forkrun-under-
kills still finishes exact, and the pool's under-kill outcome is
not a slower number -- it is job failure (`bench_pool_fault`:
survived=False).

**Why stream per-kill tax (~2s) >> map (~0.2-0.45s) — probed 2026-12-23:**
single-kill timeline probes (3.6 GiB, kill mid-stream): other
workers keep completing instantly (+0.000s), but the killed
batch's replay completion lands at +1.57s unprofiled vs +0.012s
under strace (clone +159ms after death incl. the deliberate
50-200ms SIGKILL backoff, W-REL5-C9). Same quantum-timing
bimodality family as the drain fix: the recovery episode
(classify -> backoff -> fork/respawn -> replay) executes on the
consumer/reactor thread, so ordered emission stalls at the hole
for the episode duration; map mode hides most of it because the
C drain/orderer processes keep collecting in parallel. The
episode latency is bimodal (12ms fast mode vs 1.6s slow mode)
depending on reactor-round timing at death. Post-rental
optimization candidate: overlap respawn fork/init off the
consumer thread, or shrink death-classification quanta on the
stream path. At realistic MTBF (minutes+) the tax is negligible
either way; at MTBF=0.1s stream-mode recovery throughput caps
at ~0.5 kills/s serialized.

## Addendum 2026-12-23 — Ray recovery arm (same shapes, 10 GiB)

`python/benchmarks/ml/ray_mtbf.py`: Ray core tasks (max_retries=5),
segment-gated os._exit(9) kills identical in structure to the
forkrun MTBF arms, per-chunk CRC verification, exact at every count.

| Failures | Ray CRC-return MB/s | Ray full-return MB/s | Forkrun map MB/s |
|---:|---:|---:|---:|
| 0 | 5924 | 1347 | 1513 |
| 1 | 7580 (warmup variance) | 1401 | 1460 |
| 10 | 5594 | 1390 | 1341 |
| 100 | 2155 | 940 | 816 |

Readings: (1) CRC-return shape (output stays in workers) is
compute-only and not comparable to materializing pipelines;
(2) full-return is the honest peer: forkrun wins clean
(1513 vs 1347), parity at 1-10 kills, Ray ahead at 100 kills
(940 vs 816) because task retries overlap across workers and
Ray worker restart is fast -- per-kill amortized tax ~35ms at
100 kills vs forkrun map ~60ms. (3) Granularity differs: Ray
retries whole 64MiB tasks (at-least-once; side-effecting tasks
must be idempotent), forkrun replays single escrowed batches.
At realistic MTBF (minutes+) all three are within noise of
their clean rates; the differentiators at scale are exactly-once
replay scope and output materialization cost, both measured
above. Rental Phase 4 competitors tier remains the arbiter.
