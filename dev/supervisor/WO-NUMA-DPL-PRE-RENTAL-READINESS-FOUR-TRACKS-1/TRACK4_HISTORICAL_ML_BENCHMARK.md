# Track 4 — Historical ML/Python benchmark integration

**Disposition: [PASS]**

New G8 tier label: `PYTHON_ML_INPROCESS_MAP_MAX_THROUGHPUT`
(cells `histml-aware-w28`, `histml-dpl-w28`, manifest 146 → 148).

## Original benchmark recovered (verbatim, in-tree)

- `python/benchmarks/ml/bench_ml_pipeline.py` — added in commit
  `40401e26` ("repo reorganization"), last touched `b26690c2`.
  sha256 at tier run: `f17f92a9ff4e13cc…` (full hashes of all ten
  historical source files recorded in every run record's evidence:
  bench, harness, data gen, payload, four plugin sources,
  yyjson.c/h, plus the wrapper itself).
- Timing: `python/benchmarks/bench_harness.py::time_it`
  (`9969c807`): `warmup=1`, median of `trials` (default 3)
  `perf_counter` timings of in-process `forkrun.map(...)` calls.
  Throughput = records / median_seconds; G8 MB/s derives from the
  same median (input_bytes / median_seconds) — the historical
  measurement boundary, **not** subprocess wall time.
- Execution path: `mode="plugin"`, C callback via frozen ABI
  (`ml_process_light/medium/heavy`, yyjson for medium),
  `order="index"`, workers sweep default `1,2,4,8,14,28`;
  headline historical rows are the w=28 best rows. Corpus:
  `ml_data_gen.generate_data` (seeded, deterministic), generated
  untimed in a separate pregen process (the `--isolate` flow).
- Frozen invocation (this tier): pregen once into the runner tmp
  (shared corpus, cached across reps/cells), then
  `--only-system forkrun-plugin --workers 28 --records 5000000
  --variants light,medium,heavy` (bench defaults otherwise:
  trials=3, warmup=1 inside `time_it`). This is exactly
  `run_isolated()`'s per-system child invocation for the
  forkrun-plugin system, including its yyjson medium row.
  5M records/variant is the published regime (G8 closeout
  session measurements at 5M: light ~1.3, medium/heavy ~1.4,
  yyjson ~2.3 GB/s).

## Integration (thin wrapper, bench untouched)

`run_ml_bench_tier.py` (G8 dir) subprocess-invokes the bench CLI
verbatim and parses its CSV (`lines_per_s` verbatim from the
bench's own median timing). Wrapper wall (~118 s/invocation,
framework-detection imports dominate) is recorded separately and
never used as the headline. No bench file was modified; no
timing code was rewritten; warmup/trials/corpus/payloads are the
bench's own defaults.

DPL comparison cell (`histml-dpl-w28`, **adapted, labeled**):
identical invocation, but `forkrun.map` is wrapped to inject
`nodes='@4', dpl=True, dpl_q='2097152'` (the bench has no native
DPL selection; its `run()` calls `map(payload, path,
mode="plugin", workers=28, order="index")`). The aware cell is
the untouched historical reproduction; the DPL cell is an
additional comparison on the same corpus/plugins/timing.

Runner: mode `mlbench` in `run_one` (cooldown, THP env capture,
per-run freq evidence all inherited from the G8 runner);
integrity = rc 0 + all 4 rows + bench's own out-count ≥99% of
5,000,000 (medium/heavy payloads filter a small fraction by
design — the bench's documented contract, visible in its notes).
Headline `bytes_per_second` in each record = bench median
timing for the light plugin row; per-variant rows (records/s,
MB/s, input bytes+sha256, rss, notes) preserved in evidence.

## Results (this host, fake-NUMA i9, THP=always, 5M records)

Medians of 3 reps (each rep = bench median-of-3 + warmup=1),
MB/s input. Raw records: `results-histml/` (env.json captures
THP=always/shmem=always for the batch).

| Variant | Historical aware (verbatim) | DPL-adapted |
|---|---:|---:|
| light (533 MB corpus) | 1321 | 1253 |
| medium (2347 MB) | 1424 | 1418 |
| heavy (6720 MB) | 1435 | 1434 |
| medium-yyjson (2347 MB) | 2344 | 2593 |

All reps integrity-valid; per-variant values in `runs.jsonl`
evidence. The aware cell reproduces the historical class
(1.3–2.4 GB/s at w28) on current HEAD — closing the G8-era
unarchived session figures with durable records. DPL-adapted is
within noise of aware on light/medium/heavy; the yyjson delta
(+11%) is a single-host fake-topology observation, not a claim.

## Interpretation guardrails

- These are **maximum-throughput references** (in-process map
  timing, median-of-3, warmup discarded by the bench itself).
  They do not prove end-to-end application throughput and must
  not be conflated with G8 driver wall-clock cells, cleanroom
  cells, or collect-path costs.
- Corpus generation (~7 min for 5M×3 on first invocation,
  cached in the runner tmp thereafter) and framework imports
  (~118 s/invocation wall) are bench-process overheads, excluded
  from the headline by the bench's own timing design.

Gate: original source+invocation recovered ✓, logic preserved
and hashed ✓, G8 integration without timing-semantics change ✓,
repeatable in-process measurements archived (raw CSV rows in
evidence, commands/env/hashes in records) ✓, map-only vs
whole-driver separation explicit ✓.
