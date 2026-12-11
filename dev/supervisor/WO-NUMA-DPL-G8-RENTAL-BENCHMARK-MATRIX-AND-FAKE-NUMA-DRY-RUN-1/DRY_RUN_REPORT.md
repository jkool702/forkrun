# G8 dry run — production forkrun matrix (fake NUMA, i9)

**Environment:** i9-7940X, kernel 7.1.10-200.numa_emu, `numa=fake=4`
verified active (4 nodes × 28 CPUs, uniform distance 10). **Fake-NUMA
characterization only — no physical-NUMA conclusions.** Full env
snapshot in results `env.json`. Machine idle at batch start
(loadavg <1); no tuning changed; inputs page-cache warm via warmups.

**Execution:** `run_g8_benchmarks.py --section production` over
`BENCHMARK_MANIFEST.json` (109 cells total; 89 production cells),
2 warmup + 5 measured each, seeded shuffle, sha256 integrity on
every run. **Zero integrity failures.** Repeatability batch
(separate outdir+seed): medians within ≤5.2% (most ≤2%).

## Core matrix medians (MB/s, workers=14, Q=2MiB default for DPL)

Bash (primary):

| Workload | UMA | Legacy@2 | Legacy@4 | DPL@2 | DPL@4 |
|---|---:|---:|---:|---:|---:|
| W1 medium | 305 | 309 | 285 | 325 | 294 |
| W1 large | 351 | 358 | 375 | 383 | 371 |
| W2 large | 384 | — | 429 | — | 433 |
| W3 medium | 325 | — | 321 | — | 344 |
| W4 medium (CPU) | 44 | 47 | 41 | 47 | 41 |

Python locked (subset):

| Workload | UMA | Legacy@4 | DPL@4 |
|---|---:|---:|---:|
| W1 large | 233 | 254 | 271 |
| W2 medium | 151 | 160 | 156 |
| W4 medium | 95 | 95 | 97 |

Python streaming W2 medium @4: legacy 167 vs DPL 176 MB/s.

**Reading (fake topology):** all three modes sit within ~±10% per
workload — expected on fake NUMA where all nodes share CPUs and
memory bandwidth and there is no locality to exploit; medium cells
are startup/dispatch-dominated. No DPL advantage is claimed or
refuted by this dry run; that is precisely what the rental measures.
W4 (downstream CPU-bound) compresses all modes to near-parity at
14 workers (41–47 MB/s Bash), i.e. ingest-bound only on W1-class work.

## Node scaling (@2→@4)

Flat within noise on fake topology (W1 large Bash: legacy 358→375,
DPL 383→371; Python similar). N1-legacy is not a distinct path
(`--nodes=@1` routes the flat branch) — recorded, not plotted as
legacy scaling. S(N)/E(N) against a fake N1 would be meaningless;
raw T2/T4 reported only.

## Worker scaling (Bash, medians MB/s)

| Workers | W1L UMA | W1L Legacy@4 | W1L DPL@4 | W4 UMA | W4 Legacy@4 | W4 DPL@4 |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 109 | 265 | 253 | 4 | 15 | 15 |
| 4 | 265 | 257 | 256 | 15 | 15 | 15 |
| 14 | 351 | 375 | 371 | 44 | 41 | 41 |
| 28 | 363 | 357 | 396 | 40 | 45 | 46 |

Single-worker NUMA modes beat single-worker UMA on W1 (ingest-side
parallelism in scanner/indexer topology), saturating by ~14 workers;
SMT (28) adds ≤7%. Python `workers<2·nodes` is raised by
`_resolve_workers_numa` (recorded mismatch; Bash `-j` is literal).

## Q sensitivity (Bash DPL, W1 large, MB/s)

| Q | @2 | @4 |
|---|---:|---:|
| 256K | 385 | 355 |
| 1M | 385 | 376 |
| 2M (default) | 383 | 371 |
| 4M | 358 | 343 |

Flat within ~10%; **no Q selection is made from fake-NUMA data**
(default unchanged). W4 Q cells in results (downstream-bound, flat).

## Correctness

Every measured run: exit 0, sha256 output == expected transform,
DPL report/pidfile evidence present only on DPL cells, no leaked
processes after batches. Production artifacts only (synced G7C
embedded/substrate; test build used solely for labelled ownership
cells in G7D, not here).

## Deviations from WO targets (recorded)

1. Large = 4 GiB (≈1–4 s/run at measured rates), not ≥10 s/run:
   a 10 s target needs 20–40 GB inputs > 25%-RAM live-data cap.
   Runbook adaptation rule sizes rental-large from measured rate.
2. Large live data (input on disk + output per run, deleted after
   hashing) peaks ≈9 GiB < 32 GiB cap. ✓
3. W3 large and Python W3 cells omitted (exploratory); W3-medium
   covers the JSON class on both frontends via W2/W3 payloads.

Raw records: `results-production/runs.jsonl`, `summary.json`,
`env.json` (this directory); repeat batch in `results-repeat/`.
