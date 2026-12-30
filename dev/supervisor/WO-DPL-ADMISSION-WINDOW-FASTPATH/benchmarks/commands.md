# WO3 Phase B benchmark commands, environment, and notes

## Identity

- **Baseline:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
- **Instrumentation implementation commit:** `32bc4580`
- **Branch:** `WO-DPL-ADMISSION-WINDOW-FASTPATH`
- **Baseline worktree:** `/tmp/opencode/worktrees/dpl-bench-baseline`
- **WO3 worktree:** `/tmp/opencode/worktrees/WO-DPL-ADMISSION-WINDOW-FASTPATH`

## Environment

- Host: Intel i9-7940X, 14 core / 28 thread, single socket, fake NUMA
  4 logical nodes (`numa=fake=4`, all CPUs 0-27 present on each node)
- Kernel: `7.1.10-200.numa_emu.fc44.x86_64`
- Compiler: `gcc (GCC) 16.2.1 20261029 (Red Hat 16.2.1-3)`
- Python: `3.14.10`
- THP: `enabled=[always]`, `shmem_enabled=[always]`
- Fixtures (read-only, `/dev/shm/g8-bench-inputs/`):
  - `W1-large.bin`: 10,737,418,240 bytes, xxh3_128
    `c8472ff045b0da8a7c698c56181dc9ca`
  - `ML-LIGHT-p2g.bin`: 2,147,483,648 bytes, xxh3_128
    `159712659f19b08de5ee8b4824888e55`
- Substrate builds: `make -f Makefile.substrate python-substrate`
  - baseline `libforkrun_python.so` sha256
    `78592a1216bd553f55e121f1ebaeb4be95b234dfa45927596e9c2f5ce70f91c5`
  - WO3 `libforkrun_python.so` sha256
    `1e3e0b9fff620a7cb6b7fe841a6c1e0443fb996b0b7f59dc72c3c1bf17184007`

## Arms and harness

- `baseline`: unmodified baseline worktree, no instrumentation.
- `inst_off`: WO3 binary, `FORKRUN_DPL_ADMISSION_STATS` unset.
- `inst_on`: WO3 binary with `FORKRUN_DPL_ADMISSION_STATS=1`; the
  `admission_window_stats` section is present in the per-run DPL report and
  retained inside `raw.jsonl` under `report_extra`.

`harness/dpl_driver.py`, `harness/run_bench.py`, `harness/cases_wo3.json`.
Each run is a fresh driver subprocess timing `forkrun.map(...)` plus output
consumption with `time.perf_counter_ns()`, `order="index"`, `dpl=True`.
Discard cases verify the DPL report totals against the file size; JSON cases
verify full output byte count and xxh3_128 digest against the fixture.
Three-arm order rotates every repetition; one warmup per arm per case was
discarded. Reps: 5 measured per arm for five cases, 3 measured per arm for
the sustained-backpressure case.

## Exact command executed

```sh
cd /tmp/opencode/bench
python3 run_bench.py \
  --arm baseline=/tmp/opencode/worktrees/dpl-bench-baseline \
  --arm inst_off=/tmp/opencode/worktrees/WO-DPL-ADMISSION-WINDOW-FASTPATH \
  --arm inst_on=/tmp/opencode/worktrees/WO-DPL-ADMISSION-WINDOW-FASTPATH \
  --arm-env inst_on:FORKRUN_DPL_ADMISSION_STATS=1 \
  --cases-json cases_wo3.json --reps 5 --warmup 1 \
  --reps-override json-backpressure-n4-w8-q2M=3 \
  --outdir results/wo3
```

Instrumentation summary table generation (from the retained raw records):

```sh
python3 wo3-analysis.py raw.jsonl > analysis.md
```

## Notes

- All 84 measured runs in `raw.jsonl` are `verified: true`.
- `analysis.md` reports per-executor averages of the aggregate
  instrumentation counters; totals are sums across executor threads.
- `json-backpressure-n4-w8-q2M` (2 GiB JSON, 4 executors, 8 workers)
  intentionally creates sustained read-ahead-window pressure: ~9.5% of
  admission attempts proceeded immediately, with 930 after-wait admissions
  and 1491 condition-variable waits in the measured run.
- This is fake NUMA on one socket; no physical cross-socket claim is made.
