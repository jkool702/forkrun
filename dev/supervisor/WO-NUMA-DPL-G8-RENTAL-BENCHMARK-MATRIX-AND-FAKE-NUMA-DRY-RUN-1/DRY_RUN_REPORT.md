# G8 dry run — production forkrun matrix (fake NUMA, i9) — FINAL

**Environment:** i9-7940X, kernel 7.1.10-200.numa_emu, `numa=fake=4`.
**Fake-NUMA characterization only — no physical-NUMA conclusions.**
Two tiers (never mixed in one summary):
- **Madvise tier (baseline):** THP `enabled=[madvise] shmem=[never]`.
  First dry run complete at 256MiB/4GiB (disk/ZFS fixtures, results in
  `results-m1-first-dryrun/`), then 10GiB/tmpfs rerun stopped at
  173/~623 records by owner direction (`results-madvise-partial/`).
  4GiB vs 10GiB medians on completed cells: ratio 0.94–1.14× — startup
  was already amortized at 4GiB for large cells; disk-vs-tmpfs <5%.
- **THP tier (headline):** `enabled=[always] shmem_enabled=[always]`,
  10GiB tmpfs fixtures, C-plugin + discard tiers + core spot cells
  (`results-production/`). Repeatability (madvise tier, separate
  batch): medians within ≤5.2%.

## THP tier medians (MB/s, workers=14 unless noted)

Discard ceilings (zero payload/output work, full pipeline):

| Cell | Median |
|---|---:|
| Bash `:` UMA | 3740 |
| Bash `:` legacy@4 | 4349 |
| Bash `:` DPL@4 | 5318 |
| Python None UMA | 2635 |
| Python None DPL@4 | 5748 (3/5 valid; see wedge note) |

C-plugin tier (ML fixtures, 2GiB, self-consistent validation —
identical output sha across modes verified in spike + per-run):

| Variant | Bash UMA | Bash legacy@4 | Bash DPL@4 | Py UMA | Py legacy@4 | Py DPL@4 |
|---|---:|---:|---:|---:|---:|---:|
| light | 459 | 447 | 458 | 370 | 376 | 366 |
| medium | 561 | 526 | 532 | 477 | 452 | 453 |
| medium-yyjson | 741 | — | 662 | 565 | — | 531 |
| heavy | 705 | — | 645 | 643 | — | 613 |

Core spot cells under THP (echo payloads, 10GiB): Bash W1 UMA 367 /
legacy@4 378 / DPL@4 373; Bash W2 DPL@4 408; Python W1 UMA 287 /
legacy@4 272 / DPL@4 276 — THP deltas vs madvise tier on identical
cells: −4%..+19% (largest Python UMA +18.6%). Echo-payload cells are
dispatch/spill-bound; THP's memfd-backing effect is small there and
large only where fanout/faulting dominates (discard ceilings, Stage0).

**Plugin-rate honesty note:** published ML-bench plugin figures
(~1.4–1.6 GB/s class) used workers up to 28, smaller corpora
(50k–5M records), and (headline grid) the cleanroom launcher path.
This tier used workers=14, 2GiB fixtures, in-process reactor paths.
The gap is configuration/path, not integrity: outputs are
byte-identical across modes. Rental should include workers=28
plugin cells and a cleanroom-plugin variant to chase that regime.

## Wedge observation (discard-DPL cell, THP tier)

One measured rep of `discard-pylocked-w1-large-dpl-n4` wedged:
producer F-blocked at major 3608 = scanner0 pin 1560 + 2048, scanner0
stuck in its adaptive-commit loop (`write_idx` frozen, workers
claim-spinning). State snapshot (twice, 90 s apart, identical):
publish=3608, node0 head/tail/ready=945/944/945, scan_claim=1560 vs
~3600 elsewhere. Runner timeout recorded the failure; orphaned
pipeline was killed by exact PIDs (one following rep collateral-
killed during investigation, recorded fail; reps 3–5 passed at
5.7 GB/s). This is a *different* stall from G7A's over-claim cycle
(that fix held: Qn=−1 admits). Mechanism hypothesis: scanner
commit-loop waits on workers passing a chunk bound while workers
wait on the cum-chain the scanner itself must advance — the
EOF-protocol anti-pattern (a wait without a higher-priority exit
except abort). **Production fix is out of G8 scope** (§43); recommend
a follow-up WO against the scanner commit loop with this state
snapshot. Runner now unwinds timeouts via SIGINT-first protocol
abort + exact-PID descendant cleanup.

## Records

`results-production/` (THP headline), `results-stage0/` (THP Stage0),
`results-madvise-partial/` (173-record madvise subset),
`results-m1-first-dryrun/` + `results-m1-stage0/` + `results-repeat/`
(first dry run, historical). Zero integrity failures in THP tier
except the wedged rep + collateral rep above (both recorded).
