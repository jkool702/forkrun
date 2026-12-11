# G8 dry run — production forkrun matrix (fake NUMA, i9) — FINAL

**Environment:** i9-7940X, kernel 7.1.10-200.numa_emu, `numa=fake=4`.
**Fake-NUMA characterization only — no physical-NUMA conclusions.**

Three tiers, never mixed in one table (different THP states and
measurement boundaries):

- **M1 first dry run** (256MiB/4GiB, disk/ZFS fixtures, THP madvise):
  complete 89-cell matrix; startup-dominated at medium sizes.
  Archived in `results-m1-first-dryrun/`.
- **M2 madvise partial** (10GiB tmpfs): 201 records (143 measured +
  58 warmup, 29 cells), stopped by owner direction for THP+plugin
  tiers (`results-madvise-partial/`).
  4GiB→10GiB medians on completed cells: 0.94–1.14× (startup already
  amortized at 4GiB for large cells; disk-vs-tmpfs <5%).
- **THP tier** (`enabled=[always]`, `shmem_enabled=[always]`, 10GiB
  tmpfs fixtures, 5s cooldown between runs): plugin + discard +
  core-spot cells (`results-production/`), plus cleanroom-exec cells
  (`results-thp-cleanroom/`, in-process `map()` timing).

## THP tier — discard ceilings (zero payload/output work)

| Cell | Median MB/s |
|---|---:|
| Bash `:` UMA | 3740 |
| Bash `:` legacy@4 | 4349 |
| Bash `:` DPL@4 | 5318 |
| Python None UMA | 2635 |
| Python None DPL@4 | 5748 (3/5 valid; 1 wedge + 1 collateral kill, below) |

Full pipeline (ingest→index→scan→claim→ack→fallow) with payload
neutered: the machinery ceiling. The discard tier ran under THP
only (no madvise discard baseline was captured in this package);
the THP-vs-madvise contrast on identical cells is in the core
spots below (−4%..+19%), i.e. small where dispatch dominates.

## THP tier — C-plugin cells (ML fixtures, 2GiB, workers=14)

| Variant | Bash UMA | Bash legacy@4 | Bash DPL@4 | Py UMA | Py legacy@4 | Py DPL@4 |
|---|---:|---:|---:|---:|---:|---:|
| light | 459 | 447 | 458 | 370 | 376 | 366 |
| medium | 561 | 526 | 532 | 477 | 452 | 453 |
| medium-yyjson | 741 | — | 662 | 565 | — | 531 |
| heavy | 705 | — | 645 | 643 | — | 613 |

Wall-timed whole-subprocess (startup + join + output write included).
Modes within ~10% per variant on fake topology.

## Cleanroom-exec tier (Python, workers=28, map-only timing)

Launcher forks workers from a ~3MB C parent (no Python fork tax);
DPL ingest in launcher (fresh-only v1, `94c3345c` + final-package
dispatch-guard fix and tests in `test_cleanroom_numa.py`).
In-process `map()` timing (MAP_NS), comparable to ML-bench `time_it`:

| Variant | Legacy@4 (cleanroom) | DPL@4 (cleanroom) |
|---|---:|---:|
| light | 793 | 790 |
| medium | 934 | 937 |
| medium-yyjson | — | 1295 |

MB/s input (medians of 5 measured reps, 5/5 valid per cell;
verified from `results-thp-cleanroom/runs.jsonl`). Output sha
identical across modes per variant.
For reference only (session measurement, NOT archived in this
package): the ML bench plugin leg (`bench_ml_pipeline.py
--only-system forkrun-plugin --isolate`, workers=28, 5M-record
corpora) measured earlier the same day on this host on both the
worktree and the `/mnt/ramdisk` reference tree at light
1283–1307, medium 1414–1418, heavy 1428, yyjson 2340–2357 MB/s.
Remaining gap vs cleanroom cells: corpus shape, collect path
(in-process map returns collected list vs launcher result-memfd
readback), and thermal state. Rental should include workers=28
in-process plugin cells (ML-bench shape, archived) beside
cleanroom cells to close this accounting.

## Core spot cells under THP (echo payloads, 10GiB, wall)

Bash W1: UMA 367 / legacy@4 378 / DPL@4 373 MB/s. Bash W2 DPL@4 408.
Python W1: UMA 287 / legacy@4 272 / DPL@4 276.
THP deltas vs madvise tier on identical cells: −4%..+19% — echo
cells are dispatch/spill-bound; THP matters where memfd faulting
dominates (discard ceilings, Stage0), as expected.

## Wedge observation (discard-DPL cell, THP tier)

One measured rep of `discard-pylocked-w1-large-dpl-n4-w14-q2M`
wedged. State snapshot, sampled twice 90 s apart and identical:
producer F-blocked at `publish_idx=3608` = scanner0 pin
`scan_claim_major=1560` + 2048 (the F-window was exactly full);
node0 head/tail/ready = 945/944/945, `indexer_major≈3605`,
read/write ≈ 13177/13273 (all other nodes' scanners ≈3600).
Scanner0 frozen in its adaptive-commit loop (`write_idx` frozen,
100 µs usleep loop); node0 workers claim-spinning on an unready
cum-chain batch. Distinct from the G7A over-claim cycle (that fix
held: Qn=−1 admits). Mechanism hypothesis: the scanner commit
loop waits on workers passing a chunk bound while the workers
wait on the cum-chain the scanner itself must advance — the
EOF-protocol anti-pattern (a wait without a higher-priority exit
except abort). Runner timeout recorded the failure (recorded
fail, not hidden); the orphaned pipeline was killed by exact
PIDs and one following rep was collateral-killed and recorded
fail; reps 3–5 passed at 5.7 GB/s. Runner now unwinds timeouts
via protocol SIGINT-first abort (EOF_PROTOCOL §2) + exact-PID
descendant cleanup. Production fix is a follow-up WO (out of G8
scope); see FINAL_REPORT §5.

## Records

`results-production/` (THP in-process), `results-thp-cleanroom/`,
`results-stage0/` (THP Stage0), `results-madvise-partial/`,
`results-m1-first-dryrun/`, `results-m1-stage0/`, `results-repeat/`.
Zero integrity failures except the wedged rep + one collateral rep
killed during orphan cleanup (both recorded, neither hidden).
