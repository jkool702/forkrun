# G8 benchmark inventory (Gate 0, at 1ba13bf3)

| Benchmark | Source | Invocation | Path | Input | Workers/Nodes | Validation | Status |
|---|---|---|---|---|---|---|---|
| bench_harness + core suites | `python/benchmarks/bench_harness.py`, `core/bench_*.py` | `python3 -m benchmarks...` / run_all.py | Python UMA/NUMA frontends vs frameworks | scales small/med/large = 100k/1M/10M lines (~13MB–130MB) | configurable | exact counts (test_bench_integrity) | **Usable as workload definitions** (light/medium/heavy payloads); G8 runner reuses classes with frozen fixtures |
| ml pipeline | `python/benchmarks/ml/bench_ml_pipeline.py` | `python3 bench_ml_pipeline.py` (--isolate) | forkrun vs subprocess/ray/dask etc. | light/medium/heavy record sets | 28w in published grid | exact output assertion | Usable (framework comparison; single-path forkrun cells reusable) |
| NUMA 5M | `python/benchmarks/ml/bench_numa_5m.py`, `bench_numa.py` | flags per file | Python NUMA modes | 5M records | nodes auto/@N | exactness in harness | Needs adaptation (no DPL/legacy mode split) |
| EPYC rental scripts | `epyc/40_bench_ml5m.sh` … `51_bench_core.sh`, `44_bench_headline.sh` | `bash epyc/4x_*.sh` | Bash forkrun headline grid (UMA vs NUMA auto) | 5M/20M corpora | 28w headline | exact counts | **Usable as rental-grid precedent**; G8 runbook extends with mode/Q splits |
| Stage0 incumbents | `python/benchmarks/stage0/run_stage0.py` (+sh) | `bash run_stage0.sh` | forkrun substrate vs mp-pool/futures/parallel | jsonl/transform/tokenize profiles | varies | per-leg checks | Usable (framework context; not materialization variants) |
| Stage0 materialization variants | `stage0/dist_ingest/` **absent at HEAD**; at `acdfa285` (sibling branch): `prefault_pipeline` binary (uma_direct/lazy/serial_madvise/pipeline_madvise) + credits `distributed_faa` binary ({pwrite,mmap}×{lazy,serial,pipeline}) | bench drivers `prefault_bench.py`, `distributed_faa_bench.py` | Stage0-only binaries | stdin streams, slot/claim sized | nodes arg | internal integrity (full) + accounting | **Not present at frozen commit** — dry-run from extracted acdfa285 tree, labelled; rental requires landing the tree first (separate WO) |
| dist_ingest lib policies | same acdfa285 tree (`dist_ingest.c` FIXED_FAA/LOCAL/RELATIVE/CENTRALIZED policies) | via distributed_faa/prefault programs | Stage0-only | — | — | invariant asserts (opt-in) | Inventory only; policies exercised through the two binaries above |
| Cleanroom benches | `python/benchmarks/bench_cleanroom*.py`, `dev/supervisor/bench_cleanroom_backends.py` | flags per file | cleanroom launcher (UMA ordinary ingest only) | light corpora | — | exact counts | Excluded: cleanroom has no DPL/NUMA ingest (G5 §14) |
| Throughput/streaming benches | `python/benchmarks/core/bench_throughput.py`, `bench_streaming*.py`, `throughput/`, `streaming/` | per file | Python frontends | generated | varies | exactness | Needs adaptation for mode split; classes reused |
| Legacy/historical | `LEGACY/hyperfine_benchmark/`, `ring_loadables/OLD_MISC/benchmark*.out`, `UNIT_TESTS/run_benchmark_functions.bash` | historical | mixed | historical | — | historical | **Obsolete** — excluded (pre-DPL, superseded by epyc/headline grids) |
| Pressure fixtures | G6/G7 controllers (`UNIT_TESTS/g6_controller.py`, `g7b_wrap_controller.py`) | §见 reports | DPL test build | 12MiB–49MB | @2/@4 | byte-exact + trace | Reused for ownership/correctness cells, not throughput |
| bench_m2_lifecycle / splice | `tools/bench_m2_lifecycle.py`, `tools/bench_splice.py` | per file | lifecycle/splice paths | small | — | per-file | Excluded from G8 matrix (orthogonal paths, not ingest modes) |

## Path identification (source-verified)

- **UMA:** Bash no `--nodes` → flat pipeline (`ring_copy` ingest);
  Python `nodes="1"` → materialized UMA executors.
- **Legacy NUMA:** Bash `--nodes=@N` with no `FORKRUN_NUMA_INGEST`
  (dispatch argv[4]=ordered flag ⇒ `ring_numa_ingest_main`, the
  original single-process ingest: one ingest process whose
  coordinator thread + internal threads perform ingest with its
  own memory-policy handling); Python `dpl=False` ⇒
  `fr_py_numa_ingest`. Neither is DPL (attestation absent).
- **DPL:** Bash canonical env selection (direct builtin,
  `DPL_LAUNCH_V1` attested; report JSON per run records Q/totals);
  Python `dpl=True` ⇒ `fr_py_dpl_ingest` (pidfile hook presence).
- **Stage0:** standalone binaries from acdfa285 tree (above);
  `uma_direct` there is a Stage0-internal shared-reader baseline,
  **not** production UMA.
