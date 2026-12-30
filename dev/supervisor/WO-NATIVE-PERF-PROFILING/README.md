# WO-NATIVE-PERF-PROFILING — profiling harness and artifacts

This directory contains the reusable native-perf profiling harness, case
manifest, flamegraphs, summaries, and reports for the six selected canonical
G8 benchmark cases.

## Prerequisites (observed on this host)

- Linux x86_64, Fedora Linux 44, kernel `7.1.10-200.numa_emu.fc44.x86_64`
- Intel i9-7940X, 14 cores / 28 threads, one socket; fake NUMA 4 logical
  nodes (`numa=fake=4`, all CPUs 0-27 on every node, distances all 10).
  **No physical multi-socket locality conclusions come from this host.**
- THP: `enabled=[always]`, `shmem_enabled=[always]`
- `sysctl kernel.perf_event_paranoid=1` (already set; no sysctl changes made),
  `kernel.kptr_restrict=0`
- `/usr/bin/perf` — `perf version 7.3.8-200.fc44.x86_64`; `cycles` event and
  DWARF call graphs (`--call-graph dwarf,16384`) work unprivileged
- FlameGraph checkout at `/mnt/ramdisk/FlameGraph` (git SHA
  `41fee1f99f9276008b7cd112fca19dc3ea84ac32`), not modified
- `python3` 3.14.10 with `xxhash` (used for fixture/output xxh3_128
  validation), `jq`, `sha256sum`, `readelf`, `objdump`, `addr2line`, `nm`,
  `gcc` 16.2.1
- Fixtures (read-only, already present from the G8 dry run):
  - `/dev/shm/g8-bench-inputs/W1-large.bin` — 10,737,418,240 B, xxh3_128
    `c8472ff045b0da8a7c698c56181dc9ca`
  - `/dev/shm/g8-bench-inputs/ML-LIGHT-p2g.bin` — 2,147,483,648 B,
    xxh3_128 `159712659f19b08de5ee8b4824888e55`

Off-CPU/scheduler tracing is **not available unprivileged** on this host
(`perf sched record` cannot read `/sys/kernel/tracing` trace events; tracefs
is mode 0700 root; `bpftrace` requires root; `bpf-offcputime` fails with
EPERM/missing kernel BTF). No privilege or sysctl changes were made.

## Profiling build (preserves optimized codegen)

The normal build has no `-g`. The profiling build uses the same worktree and
optimized flags plus `-g`; **normal build configuration is untouched**.

```sh
cd /tmp/opencode/worktrees/WO-NATIVE-PERF-PROFILING
CFLAGS='-O1 -fPIC -Wall -Wextra -g' make -f Makefile.substrate python-substrate
```

Effective flags (also in `profiling-build.log` and `metadata.json`):
`-O1 -fPIC -Wall -Wextra -g -ffile-prefix-map=$(CURDIR)=. ...` with the
normal `-DSHELL -DHAVE_CONFIG_H -I/usr/include/bash ...` and link flags
`-shared -Wl,--no-undefined -ldl -lrt -pthread -Wl,--build-id=none`.
The resulting `.so` has DWARF `.debug_*`/`.symtab`. Its `.text` section
SHA-256 `e42ff6e3...` is byte-identical to the normal baseline build's
`.text`, proving `-g` did not change generated code. The profiling snapshot
is saved at
`$HOME/forkrun-perf-artifacts/04c912de/build/libforkrun_python.profiling.so`
(sha256 `2db1df20...`); normal baseline substrate sha256 is `78592a12...`.

## Cases

`cases.json` selects existing G8 manifest cells (no new workload semantics).
The harness imports `run_g8_benchmarks.py` to reuse its `py_command` driver
template and `build_plugins()` unchanged; `cases.json` records each exact
manifest path, benchmark_id, fixture, input hash, expected DPL report fields
and expected output digest.

| case | G8 cell / manifest | workload / mode | config |
|---|---|---|---|
| `dpl-discard-n4-w14` | `discard-pylocked-w1-large-dpl-n4-w14-q2M` (FULLDRY) | Case 1a: DPL regular file, discard | W1 10 GiB, 4 logical nodes, 14 workers, Q=2 MiB |
| `dpl-discard-n4-w28` | `wscale-pylocked-discard-dpl-n4-w28` (FULLDRY) | Case 1b: DPL discard, worker contrast | W1 10 GiB, 4 nodes, 28 workers, Q=2 MiB |
| `dpl-discard-n2-w14` | `discard-pylocked-w1-large-dpl-n2-w14-q2M` (RENTAL) | Case 1c: DPL discard, shard contrast | W1 10 GiB, 2 nodes, 14 workers, Q=2 MiB |
| `dpl-real-plugin-n4-w14` | `plugin-pylocked-ml-light-p2g-dpl-n4-w14-q2M` (FULLDRY) | Case 2: DPL real scanning/worker workload | ML-LIGHT 2 GiB, C plugin `ml_process_light`, 4 nodes, 14 workers |
| `dzc-pipe-discard-n4-w28` | `discard-pylocked-w1-large-dpl-zc-n4-w28-q2M` (FULLDRY) + `--pipe-input` | Case 3: DZC pipe discard | W1 10 GiB via real pipe (`cat` producer), 4 nodes, 28 workers, zero_copy |
| `dzc-pipe-real-plugin-n4-w14` | `plugin-pylocked-ml-light-p2g-dpl-zc-n4-w14-q2M` (FULLDRY) + `--pipe-input` | Case 4: DZC pipe real workload | ML-LIGHT 2 GiB via pipe, C plugin, 4 nodes, 14 workers, zero_copy |

The RENTAL n2 cell uses size_class `t10g` (10 GiB, same W1 analytic pattern);
the existing `W1-large.bin` has the same size and xxh3 hash and is reused.

## Harness usage

`perf_harness.py` reuses G8 driver generation/plugin build and validates every
arm (rc==0, DPL report fields, total acquired/materialized == input bytes,
output byte count and xxh3_128 digest). Transient output files are written to
scratch and removed after hashing; raw profiler artifacts go under
`--artifacts-root`.

```sh
cd /tmp/opencode/worktrees/WO-NATIVE-PERF-PROFILING
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/perf_harness.py list

# One case, unprofiled correctness/timing runs (repeatable baseline):
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/perf_harness.py unprofiled \
  --case dpl-discard-n4-w14 --reps 3 \
  --artifacts-root /home/anthony/forkrun-perf-artifacts/04c912de

# perf stat: -d -r 5 and a compact selected-event set:
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/perf_harness.py stat \
  --case dpl-discard-n4-w14 --repeat 5 \
  --events cycles,instructions,branches,branch-misses,cache-references,cache-misses,task-clock,context-switches,cpu-migrations,page-faults \
  --artifacts-root /home/anthony/forkrun-perf-artifacts/04c912de

# perf record with DWARF call graph, inherit, then perf script/fold/report:
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/perf_harness.py record \
  --case dpl-discard-n4-w14 \
  --artifacts-root /home/anthony/forkrun-perf-artifacts/04c912de \
  --svgs-dir dev/supervisor/WO-NATIVE-PERF-PROFILING/flamegraphs \
  --reports-dir dev/supervisor/WO-NATIVE-PERF-PROFILING/perf-reports

# Conversion-only subcommands (existing perf.data):
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/perf_harness.py fold \
  --case dpl-discard-n4-w14 \
  --perfdata /home/anthony/forkrun-perf-artifacts/04c912de/dpl-discard-n4-w14/perf.data \
  --artifact-dir /tmp/fold-out --svg /tmp/out.cpu.svg
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/perf_harness.py report \
  --case dpl-discard-n4-w14 \
  --perfdata /home/anthony/forkrun-perf-artifacts/04c912de/dpl-discard-n4-w14/perf.data \
  --artifact-dir /tmp/report-out --out-dir /tmp/reports
```

The exact serial campaign that produced the committed results:

```sh
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/perf_harness.py all \
  --artifacts-root /home/anthony/forkrun-perf-artifacts/04c912de \
  --svgs-dir dev/supervisor/WO-NATIVE-PERF-PROFILING/flamegraphs \
  --reports-dir dev/supervisor/WO-NATIVE-PERF-PROFILING/perf-reports \
  --reps 3 --stat-repeat 5 --freq 99 --event cycles \
  --call-graph dwarf,16384 \
  --selected-events cycles,instructions,branches,branch-misses,cache-references,cache-misses,task-clock,context-switches,cpu-migrations,page-faults
```

Then regenerate the machine-readable analysis and artifact checksums:

```sh
python3 dev/supervisor/WO-NATIVE-PERF-PROFILING/analyze_profiles.py \
  --artifacts-root /home/anthony/forkrun-perf-artifacts/04c912de \
  --out-dir dev/supervisor/WO-NATIVE-PERF-PROFILING
```

## Profiling settings and rationale

- `perf record -F 99 -e cycles --call-graph dwarf,16384 --inherit -o perf.data -- <G8 driver argv>`.
  `--inherit` covers the forked scanner/indexer/ingest/workers; DWARF was
  chosen because the optimized `-O1` build does not use frame pointers and
  DWARF produced complete native stacks in both user and kernel space.
- Flamegraph pipeline:
  `perf script -i perf.data -F comm,pid,tid,time,event,ip,sym,dso` ->
  `stackcollapse-perf.pl` -> `flamegraph.pl --title '<case> — native CPU samples'
  --countname samples`. The explicit field list omits sample period so
  stackcollapse weights each sample as 1 (sample-count basis, as required);
  `trace` is omitted because this perf rejects it for hardware events.
- `perf report` sort keys are `comm,pid,dso,symbol`; this perf 7.3.8 has no
  `tid` sort key. Per-case self reports and top inclusive reports are in
  `perf-reports/`; full text/raw data are persistent.
- `perf stat`: both `-d -r 5` and the compact selected-event set above,
  repeated 5 times in one perf invocation. Raw logs are in `perf-stat/`;
  multiplexing/scaling percentages are retained. `-d` had some events
  `<not counted>` and heavy multiplexing; the selected set achieved ~67%
  enabled for cycles and ~83% for instructions/branches/cache events, still
  approximate and never treated as exact.

## Known limitations

- **Fake NUMA single socket** (`numa=fake=4`, all CPUs on every node):
  no physical cross-socket locality or remote-bandwidth evidence.
- **No off-CPU trace**: blocked time/wait attribution is capability-limited
  (see above). CPU profiles include kernel frames seen while on CPU
  (syscalls/spin paths) but do not quantify sleeping time.
- **Sample counts, not durations**: flamegraph widths are sample shares,
  not per-call timing; `perf record` map-phase overhead was within run noise
  (`−4.8%..+5.0%`), while `perf` tool startup adds external wall time
  outside the workload's timed map phase.
- **Canonical G8 driver includes parent output collection**:
  the Python driver's `b"".join(bytes(x) for x in out)` is inside
  `G8_MAP_NS`; this is visible as ~39–40% of plugin-case timed wall and is
  documented in `FINAL-REPORT.md`, not attributed to the C engine.
- **DPL/DZC transfer selection was not changed**; no engine/scanner/DPL/DZC
  algorithms or protected files were modified by this WO.
- **Raw artifacts are private** (`perf.data` can contain process/execution
  context): retained under `$HOME/forkrun-perf-artifacts/04c912de/`, not
  uploaded/committed. `artifacts-manifest.json` lists absolute path, size,
  and SHA-256 of every artifact file.

## Files

- `cases.json` — selected canonical cases and validation identities
- `perf_harness.py` — reusable unprofiled/stat/record/fold/report runner
- `analyze_profiles.py` — profile parser and summary/manifest generator
- `flamegraphs/*.cpu.svg` — six native C CPU flamegraphs (sample-count basis)
- `perf-reports/` — `perf report --stdio` self summaries and inclusive tops
- `perf-stat/` — raw `perf stat -d` and selected-event logs
- `analysis-tables.md`, `results-summary.json` — timing, counters, sample breakdowns
- `metadata.json` — baseline/build/kernel/CPU/perf/FlameGraph/workload identities
- `artifacts-manifest.json` — persistent raw artifact paths/sizes/SHA-256
- `profiling-build.log` — exact profiling build output
- `parent-join-split.json` — map-vs-parent-join diagnostic for plugin cases
- `FINAL-REPORT.md` — methodology, interpretation, ranked findings, follow-ups
