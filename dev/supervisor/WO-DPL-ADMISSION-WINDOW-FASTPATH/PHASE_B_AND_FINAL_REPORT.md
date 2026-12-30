# WO3 — DPL admission-window mutex investigation: Phase B + final report

- **Work order:** `WO3-DPL-Admission-Window-Investigation.md`
- **Branch:** `WO-DPL-ADMISSION-WINDOW-FASTPATH`
- **Baseline SHA:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
- **Phase A implementation commit:** `32bc4580`
- **Outcome:** **Outcome A — Instrumentation-only.** Admission mutex
  contention is not a material contributor to end-to-end DPL cost.
  Phase C/D fast path was not implemented. Per WO3, the branch is kept
  isolated and not merged automatically.
- **Push:** coordinator pushes this branch (with report/benchmark commit)
  to `origin/WO-DPL-ADMISSION-WINDOW-FASTPATH`; no merge.

## 1. What was measured

Three arms on the same host/configuration:

- `baseline`: unmodified baseline worktree (`04c912de`), uninstrumented.
- `inst_off`: WO3 binary (`32bc4580`), `FORKRUN_DPL_ADMISSION_STATS` unset
  (instrumentation disabled; no timing reads/counters).
- `inst_on`: WO3 binary with `FORKRUN_DPL_ADMISSION_STATS=1`, emitting
  `admission_window_stats` in the DPL JSON report.

Host: Intel i9-7940X, 14 core / 28 thread, single socket, fake NUMA 4
logical nodes (`numa=fake=4`; all CPUs on each node), kernel
`7.1.10-200.numa_emu.fc44.x86_64`, Python 3.14.10, THP always/shmem
always. Fixtures (read-only): `W1-large.bin` 10 GiB (discard cases) and
`ML-LIGHT-p2g.bin` 2 GiB (JSON scanning/worker + backpressure cases).

Method: paired, interleaved, rotating arm order; 1 discarded warmup per
arm per case; 5 measured reps per arm for five cases and 3 measured reps
per arm for the sustained-backpressure case; fresh driver process per
run; `forkrun.map(..., dpl=True, order="index")` timed from call through
output consumption with `perf_counter_ns()`. Discard cases verify DPL
report totals == file size; JSON cases verify full output bytes and
xxh3_128 digest == fixture. All 84 measured runs are `verified: true`.
Exact commands, raw records, summary, and analysis are under
`benchmarks/`.

## 2. End-to-end timing (medians; ms)

| case | baseline | inst_off | inst_on | inst_on vs baseline |
|---|---:|---:|---:|---:|
| discard-low-n2-q2M | 1849.06 | 1863.74 | 1868.19 | +1.04% |
| discard-med-n4-q2M | 1646.92 | 1641.16 | 1650.85 | +0.24% |
| discard-high-n8-q2M | 1655.26 | 1663.93 | 1667.30 | +0.73% |
| discard-high-n8-q64K | 3519.23 | 3493.83 | 3525.67 | +0.18% |
| json-scan-n4-q2M | 6299.02 | 6306.07 | 6376.43 | +1.23% |
| json-backpressure-n4-w8-q2M | 9635.51 | 9689.97 | 9638.10 | +0.03% |

Run-to-run spreads were ~1–3% (low-n2 ~3.5–5%). Deltas are within normal
variation; no arm shows a reproducible end-to-end change.

## 3. Instrumented admission stats (inst_on medians)

Per-executor averages = aggregate totals summed across executor threads /
executor count. Detailed table in `benchmarks/analysis.md`; raw counters
in `benchmarks/raw.jsonl` (`report_extra.admission_window_stats`).

| case | exec/shard | effective W | attempts | immediate | after wait | cv waits (timeouts) | cv wait avg/exec ms | mutex wait avg/exec ms | mutex hold avg/exec ms | admission % elapsed |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| discard-low-n2-q2M | 2/2 | 20 | 5122 | 100.0% | 0 | 0 (0) | 0.00 | 0.082 | 0.170 | 0.0135% |
| discard-med-n4-q2M | 4/4 | 36 | 5124 | 85.3% | 752 | 781 (0) | 139.03 | 0.058 | 0.144 | 0.0122% |
| discard-high-n8-q2M | 8/8 | 68 | 5128 | 87.1% | 659 | 825 (0) | 157.19 | 0.037 | 0.074 | 0.0067% |
| discard-high-n8-q64K | 8/8 | 68 | 163848 | 100.0% | 52 | 127 (0) | 3.27 | 13.085 | 1.293 | 0.4078% |
| json-scan-n4-q2M | 4/4 | 36 | 1028 | 31.4% | 705 | 1508 (0) | 2935.01 | 0.009 | 0.095 | 0.0016% |
| json-backpressure-n4-w8-q2M | 4/4 | 36 | 1028 | 9.5% | 930 | 1491 (0) | 5261.64 | 0.010 | 0.173 | 0.0019% |

Observations:

- **Admission mutex wait is tiny.** Even at the highest claim rate
  (`q64K`, 8 executors, 163,848 admission attempts), average per-executor
  mutex wait is 13.1 ms over a 3.53 s run = **0.37%** of elapsed; total
  admission time (wait + hold) is 0.41% of elapsed. At 2 MiB claims it is
  <0.014% everywhere.
- **Condition-variable waits are backpressure, not mutex contention.**
  They appear when the read-ahead window is full (`json`/backpressure
  cases: avg 2.9–5.3 s per executor waiting for publication progress) and
  are the intended admission-window behavior, with zero timeouts/errors.
- **Instrumentation overhead** (`inst_on` vs `inst_off`, same binary):
  +0.24%, +0.59%, +0.20%, +0.91%, +1.12%, −0.54% across the six cases.
  Most are within spread; the worst high-claim-rate case (`q64K`, ~491k
  added monotonic clock reads) shows ~1%. This is documented rather than
  hidden; disabled mode adds only one cached branch per admission attempt
  and no clocks/counters.
- **Decision gate:** since admission mutex wait/hold is <0.5% of elapsed
  even in the most aggressive case and end-to-end timing differences are
  noise, an unlocked fast path cannot be justified by measurement. Per
  WO3 Outcome A, we stop at instrumentation-only and do **not** implement
  Phase C/D.

## 4. Correctness verification

Phase A tests (from `PHASE_A_INSTRUMENTATION_REPORT.md`, unchanged code):

- `test_dpl_admission_window_stats`: 2 tests, repeated, OK (byte-exact
  off/on, report schema/aggregate consistency, full-window waits,
  bounded read-ahead, unknown-size window cap).
- Combined focused suites: 36 tests OK; zero-copy/pipe-seam/blind/parity
  subset 18 tests OK; window 1 test OK.
- Coordinator independently re-ran `test_dpl_admission_window_stats`
  (2 tests OK) and all 84 benchmark runs verified output/report
  integrity.

## 5. Scope / protected files

Only `distributed_pwrite_lazy.c`, `python/tests/test_dpl_admission_window_stats.py`,
and `dev/supervisor/WO-DPL-ADMISSION-WINDOW-FASTPATH/*` were changed.
`forkrun_ring.c`, `forkrun_ring.h`, `forkrun_substrate.h`,
`substratestubs.c`, stage0 `dist_ingest` files, `frun.bash`, and
`ring_loadables/*` were untouched. No publication/queue/scanner/worker/
ordering/chunk-size/DPL-DZC transfer-selection change.

## 6. Residual concerns

- Fake NUMA single socket: cross-socket cache-line contention for `c->mu`
  is not represented here; a real dual-socket EPYC could increase wait
  time. Still, the measured headroom (<0.5%) would need a >~80x
  contention factor to become a multi-percent effect, which is unlikely
  but can be re-checked with this instrumentation on rental hardware.
- The instrumentation measures only `fr_dist_wait_window`'s mutex usage,
  not later commit/publication `c->mu` critical sections, per WO3.
