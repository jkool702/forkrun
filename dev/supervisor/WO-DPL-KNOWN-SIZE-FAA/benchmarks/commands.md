# WO2 benchmark commands, environment, and exclusions

## Identity

- **Baseline:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
- **Candidate implementation commit:** `edbc1428`
- **Branch:** `WO-DPL-KNOWN-SIZE-FAA`
- **Baseline worktree:** `/tmp/opencode/worktrees/dpl-bench-baseline`
- **Candidate worktree:** `/tmp/opencode/worktrees/WO-DPL-KNOWN-SIZE-FAA`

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
- Substrate builds (both worktrees): `make -f Makefile.substrate python-substrate`
  - baseline `libforkrun_python.so` sha256
    `78592a1216bd553f55e121f1ebaeb4be95b234dfa45927596e9c2f5ce70f91c5`
  - candidate `libforkrun_python.so` sha256
    `910f71457fa2aaf7795a393076f307d4e45f62fb750d32295d5edcb2da3e6cd7`

## Harness

`harness/dpl_driver.py`, `harness/run_bench.py`, plus the three case files.
Each measured run is a fresh driver subprocess. The driver times
`forkrun.map(...)` plus output consumption (`b"".join(bytes(x) for x in out)`)
with `time.perf_counter_ns()`; `order="index"`, `dpl=True`. For `discard`
runs it checks the DPL JSON report (`total_acquired == total_materialized ==
file size`, `failed == 0`, `cancelled == 0`). For `json` runs it checks the
full output byte count and xxh3_128 digest against the fixture.

Paired interleaved execution: one warmup per arm per case (discarded), then
5 measured repetitions per arm per case (9 for the low-concurrency recheck);
arm order alternates every repetition. Raw records (`raw.jsonl`,
`recheck-low-n2-q64K-raw.jsonl`) retain per-run elapsed ns, report fields,
substrate hash, loadavg, and the exact argv.

## Exact commands executed

```sh
cd /tmp/opencode/bench

# Discard cases (5 cases) + one superseded json case in this log.
python3 run_bench.py \
  --arm baseline=/tmp/opencode/worktrees/dpl-bench-baseline \
  --arm candidate=/tmp/opencode/worktrees/WO-DPL-KNOWN-SIZE-FAA \
  --cases-json cases_wo2.json --reps 5 --warmup 1 --outdir results/wo2

# Clean JSON case rerun with the tolerant payload / full-file digest check.
python3 run_bench.py \
  --arm baseline=/tmp/opencode/worktrees/dpl-bench-baseline \
  --arm candidate=/tmp/opencode/worktrees/WO-DPL-KNOWN-SIZE-FAA \
  --cases-json cases_wo2_json.json --reps 5 --warmup 1 --outdir results/wo2-json

# Follow-up 9-rep recheck of the one anomalous low-concurrency case.
python3 run_bench.py \
  --arm baseline=/tmp/opencode/worktrees/dpl-bench-baseline \
  --arm candidate=/tmp/opencode/worktrees/WO-DPL-KNOWN-SIZE-FAA \
  --cases-json cases_wo2_low_recheck.json --reps 9 --warmup 1 \
  --outdir results/wo2-low-recheck
```

## Exclusions and harness notes

- `excluded/superseded-json-runs.jsonl` contains the `json-scan-n4-q2M`
  records from the first run. The initial payload raised `JSONDecodeError`
  on the fixture's truncated final line, causing forkrun to retry/poison
  that final batch; output still matched the complete-line prefix, but the
  run was superseded by the tolerant-payload clean rerun in `raw.jsonl`.
- `raw.jsonl` is the clean combined set used by `wo2-summary.*`: all five
  cases (four discard + clean JSON rerun, 50 measured runs total).
- `recheck-low-n2-q64K-raw.jsonl` is the separate 9-rep follow-up of
  `discard-low-n2-q64K` (18 measured runs) used to test whether the primary
  run's −2.85% delta reproduced. It did not reproduce beyond noise.
- No measured run in the included raw files was excluded; all are
  `verified: true`.
