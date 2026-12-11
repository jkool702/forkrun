# G8 design note — rental benchmark readiness + fake-NUMA dry run

Gate 0 verified: HEAD == remote `1ba13bf372b08b9a3cab9e42f0da039f6189f5c1`,
clean tree, G1–G7 ancestors present. Production artifacts:
frun.bash sha256 `e1beca7a…`, substrate `1eb8d2c6…`, x86-64-v4 libs
`c4479757…` (embedded==libs verified G7C).

## Questions (WO §1)

Q1 DPL vs legacy single-process NUMA ingest; Q2 vs UMA/flat control;
Q3 node scaling; Q4 materialization strategy (pwrite/mmap/lazy/
prefault) — Stage0 only, never conflated with production forkrun;
Q5 end-to-end vs ingest-only (two metric tiers everywhere).

## Modes (source-verified selection)

- **UMA (A):** Bash `frun` without `--nodes` (flat `ring_copy` path,
  `FORKRUN_NUM_NODES=1` branch); Python `nodes=1` (materialized UMA
  executor). Control, unchanged code.
- **Legacy NUMA (B):** Bash `--nodes=@N` *without*
  `FORKRUN_NUMA_INGEST` env — dispatch argv[4]=ordered_flag selects
  ordinary `ring_numa_ingest_main` (single ingest process hosting the
  coordinator + its own threads; verified in source, not assumed
  single-threaded). Python `nodes=@N, dpl=False` →
  `fr_py_numa_ingest`. No wrapper involvement in either frontend.
- **DPL (C):** Bash stock canonical env selection
  (`FORKRUN_NUMA_INGEST=distributed-pwrite-lazy`, direct builtin,
  `DPL_LAUNCH_V1` attestation captured via report file per run);
  Python `dpl=True` → `fr_py_dpl_ingest` (pidfile presence as path
  evidence; attestation semantics proven in G4–G7 cells).

## Stage0 reality at this commit (Gate 0 finding)

There is **no `stage0/` tree at G7 HEAD**. The materialization-variant
implementation exists at `acdfa285` on sibling branch
`WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1`
(extracted read-only to /tmp for the dry run; source_commit recorded
per Stage0 record). Variants from source:
baseline binary modes {uma_direct, lazy, serial_madvise,
pipeline_madvise} (shared-reader, mmap+memcpy materialization);
distributed_faa DEST{pwrite,mmap} × PREP{lazy,serial_madvise,
pipeline_madvise} (6 modes incl. **distributed mmap lazy and both
prefault forms**). Rental precondition: land that tree at the rental
commit (separate WO); G8 does not import it into this branch.

## Workloads

- **W1 ingest-limited:** 16 B lines, echo payload (`cat` Bash /
  `bytes.upper` Python) — ingest/materialization ceiling.
- **W2 record processing:** 128 B JSON records; Bash scanner splitting
  + echo (printf argv payload, `-l 100`); Python per-batch
  `json.loads` field-sum, output bytes unchanged.
- **W3 JSON:** 1024 B JSON records; same payloads as W2 (parse cost).
- **W4 CPU-consuming:** W2 records + per-record burn (~1200-iter
  arithmetic, ≈1200× python-loop per record): Bash via stdin burn
  script with `-s` (all modes share spill handling in W4-Bash cells;
  documented confound), Python via burn lambda. Output unchanged.
Existing harnesses (bench_harness scales, ml_pipeline light/medium/
heavy payloads, epyc headline grid) inventoried in
BENCHMARK_INVENTORY.md; the G8 runner reuses their workload *classes*
with manifest-frozen fixtures for cross-mode comparability (the
existing harnesses measure framework-vs-framework or single-path
grids, not the A/B/C mode comparison with per-run integrity).

## Sizes, memory, timing

Medium 256 MiB, Large 4 GiB (W1/W2), W3 medium only, W4 medium
(duration from payload burn, ~10 s class). 4 GiB inputs live on disk
($HOME/g8-bench-inputs, page-cache warm after warmups); live data
(input+output) ≤ ~9 GiB < 25% RAM (32 GiB). Deviation from the
10 s/run large target is recorded: at measured 2–4 GB/s it would
require 20–40 GB inputs, violating the memory cap; the runbook's
adaptation rule sizes large = clamp(10 s × measured rate, ≥4 GiB,
25% RAM). Repetitions: production 2 warmup + 5 measured; Stage0
1 + 5. Order randomized (seeded) within each section batch; no
concurrent cells; per-run output sha256 verified before timing counts.

## Node/worker/Q axes

Nodes: UMA control; legacy/DPL @2, @4 (fake topology; N1-legacy is
not a distinct path — `--nodes=@1` routes the flat branch, recorded
as such). Noncontiguous: DPL `1,3` subset exercise (production
correctness + test-build ownership trace). Workers: 1, per-node,
14 (physical), 28 (logical) on scaling cells; core matrix at 14.
Python `workers<2×nodes` is raised by `_resolve_workers_numa`
(recorded where applicable). Q (DPL only): 256K/1M/2M(default)/4M
sensitivity on W1-large + W4; default unchanged, no selection made.

## Metrics / schema

Per-run JSONL records per WO §41 (rusage deltas for CPU/faults/ctx
switches, wall ns, sha256 in/out, peak RSS observed). Ingest-side
metrics (DPL report totals, claims) recorded where the path exposes
them; unavailable metrics are explicit `null` with reason, never
fabricated. Stats: median/min/max/MAD over measured runs; failures
recorded, never discarded.

## Gates

G8A inventory+manifest → G8B runner/schema → G8C dry run (this host,
fake=4 verified) → G8D runbook with topology-adaptation rules.
Stage0 legs run from the extracted acdfa285 tree and are labelled
source_commit=acdfa285 (stage0-only) in every record.
