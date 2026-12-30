# WO1 benchmark commands, environment, and exclusions

## Identity

- **Baseline:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
- **Candidate implementation commit:** `4b68c3d1`
- **Branch:** `WO-DPL-PER-EXECUTOR-ACCOUNTING`
- **Baseline worktree:** `/tmp/opencode/worktrees/dpl-bench-baseline`
- **Candidate worktree:** `/tmp/opencode/worktrees/WO-DPL-PER-EXECUTOR-ACCOUNTING`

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
    `5e06321e161ae07f61372e1f505432172a58937576070547e964123296011c90`

## Harness

`harness/dpl_driver.py`, `harness/run_bench.py`, plus the two case files.
Each measured run is a fresh driver subprocess. The driver times
`forkrun.map(...)` plus output consumption (`b"".join(bytes(x) for x in out)`)
with `time.perf_counter_ns()`; `order="index"`, `dpl=True`. For `discard`
runs it checks the DPL JSON report (`total_acquired == total_materialized ==
file size`, `failed == 0`, `cancelled == 0`). For `json` runs it checks the
full output byte count and xxh3_128 digest against the fixture.

Paired interleaved execution: one warmup per arm per case (discarded), then
5 measured repetitions per arm per case; arm order alternates every
repetition. Raw records (`raw.jsonl`) retain per-run elapsed ns, report
fields, substrate hash, loadavg, and the exact argv.

## Exact commands executed

```sh
cd /tmp/opencode/bench

# Discard cases (4 cases) + one superseded json case in this log.
python3 run_bench.py \
  --arm baseline=/tmp/opencode/worktrees/dpl-bench-baseline \
  --arm candidate=/tmp/opencode/worktrees/WO-DPL-PER-EXECUTOR-ACCOUNTING \
  --cases-json cases_wo1.json --reps 5 --warmup 1 --outdir results/wo1

# Clean JSON case rerun with the tolerant payload / full-file digest check.
python3 run_bench.py \
  --arm baseline=/tmp/opencode/worktrees/dpl-bench-baseline \
  --arm candidate=/tmp/opencode/worktrees/WO-DPL-PER-EXECUTOR-ACCOUNTING \
  --cases-json cases_wo1_json.json --reps 5 --warmup 1 --outdir results/wo1-json
```

## Exclusions and harness notes

- `excluded/pilot-harness-bug-raw.jsonl` is the first full pilot. It was
  excluded because the runner initially compared the JSON output against a
  complete-line-prefix digest rather than the full-file digest and marked
  both arms unverified. The fixture ends with a truncated final line.
- `excluded/superseded-json-runs.jsonl` contains the `json-scan-n4-q2M`
  records from the first clean-harness run. The initial payload raised
  `JSONDecodeError` on the fixture's truncated final line, causing forkrun
  to retry/poison that final batch; output still matched the complete-line
  prefix, but the run was superseded by the tolerant-payload clean rerun in
  `raw.jsonl`.
- `raw.jsonl` is the clean combined set used by `wo1-summary.*`: all four
  discard cases plus the clean JSON rerun (40 measured runs total).
- No measured run in `raw.jsonl` was excluded; all are `verified: true`.
