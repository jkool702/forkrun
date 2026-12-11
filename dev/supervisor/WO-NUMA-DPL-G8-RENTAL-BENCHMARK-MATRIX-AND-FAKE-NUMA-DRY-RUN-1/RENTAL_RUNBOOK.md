# G8 rental runbook — physical NUMA benchmark execution

Generated/validated against `BENCHMARK_MANIFEST.json` (frozen at
`5ff886a6`; regenerate only via `gen_manifest.py` and re-dry-run
affected cells). **No physical-NUMA conclusions may be drawn from the
fake-NUMA dry run; this runbook is the executable protocol for the
future separately-authorized rental.**

## 0. Preconditions

- Rental host with ≥2 NUMA nodes, sudo for package install only
  (no tuning changes: no governor, THP, boot-param, or cache changes).
- Repo checked out at the dry-run commit (record `git rev-parse HEAD`
  in ARTIFACT_MANIFEST; any newer commit requires re-dry-running
  affected cells and recording the delta).
- Stage0 tree landed at the rental commit (separate WO — absent at
  G8 HEAD; see DESIGN.md). Stage0 legs otherwise record
  `not-implemented-at-commit` and are skipped by the runner's
  stage0 section only after that check.

## 1. Preflight (record all outputs into the run directory)

```sh
uname -a; lscpu; free -h; swapon --show
numactl --hardware; numactl --show; numastat -m
cat /sys/devices/system/node/online
for n in /sys/devices/system/node/node*; do echo "$n: $(cat $n/cpulist)"; done
cat /sys/devices/system/node/distance
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor
cat /proc/sys/kernel/numa_balancing
git rev-parse HEAD; sha256sum frun.bash python/forkrun/libforkrun_python.so
bash ring_loadables/verify_x86_blobs.bash   # embedded==libs (x86 host)
```

Stop if: <2 online nodes; available memory < 8× the largest fixture;
swap pressure sustained; load from unrelated tenants that cannot be
excluded (record it, proceed only if load < 2).

## 2. Topology adaptation (deterministic)

From preflight `online` parse node list `NODES` (never assume 0..k):

- UMA control: unchanged (`--nodes=1` Bash / `nodes=1` Python).
- Legacy/DPL node configs: N2 = first two online nodes;
  Nall = all online nodes; Nmid (if |NODES| ≥ 6) = first
  ceil(|NODES|/2) nodes; noncontiguous = {first, last} if supported.
- Regenerate the manifest for the rental topology:
  `python3 dev/supervisor/WO-…-G8-…/gen_manifest.py` with the
  topology parameters edited in ONE place (gen_manifest.py node
  lists), diff against the frozen manifest, record the diff in
  ARTIFACT_MANIFEST.json. Workload definitions, sizes (subject to
  §31 memory rule), reps, and validation do not change.
- Large size rule: `SIZE_large = clamp(10s × dry-run median rate,
  4 GiB, 25% of RAM)`; record the chosen value + rule inputs.

## 3. Build & artifact verification

```sh
make -f Makefile.substrate python-substrate
bash ring_loadables/verify_x86_blobs.bash   # or per-arch verify on the rental arch
strings python/forkrun/libforkrun_python.so | grep -c FR_DIST_TEST_ADMISSION_TRACE  # must be 0
```

Stage0: `make -C stage0/dist_ingest/prefault_pipeline` and
`make -C stage0/dist_ingest/prefault_pipeline/distributed_faa`;
record binary hashes in ARTIFACT_MANIFEST.json. Missing Stage0 tree
⇒ Stage0 section records `not-implemented-at-commit` (do not invent
variants, do not substitute the incumbent suite).

## 4. Fixtures

The runner generates deterministic fixtures (block-repeat pattern,
sha256 recorded per fixture in runs.jsonl + ARTIFACT_MANIFEST):

```sh
G8_FIXTURE_DIR=$PWD/g8-fixtures python3 \
  dev/supervisor/WO-…-G8-…/run_g8_benchmarks.py \
  --manifest dev/supervisor/WO-…-G8-…/BENCHMARK_MANIFEST.json \
  --outdir results-rental --section production --cells <one fast cell>
```

(fixture generation happens on first use per workload/size; verify
printed sha256 prefixes against ARTIFACT_MANIFEST.json from the dry
run before measuring).

## 5. Execution (exact order)

**THP ordering (owner direction, G8): run the THP=always tier FIRST**
(`enabled=always`, `shmem_enabled=always` — record both in env.json),
including the plugin/discard ceiling cells where THP matters most
(memfd PMD backing; dry-run reference: `frun -s :` ceiling roughly
2.8 → 4.2 GB/s with THP on). Run any no-THP (`madvise`/`never`)
repetitions **last**, only if rental time remains — never let a
no-THP rerun consume time needed for the THP tier. Never flip THP
mid-batch: env.json is per-outdir, so a mid-batch flip would
silently mix tiers in one results file. Flip only between outdirs.

Run sections sequentially (runner shuffles cells within a section by
seed; never concurrent):

```sh
python3 dev/supervisor/WO-…-G8-…/run_g8_benchmarks.py \
  --manifest dev/supervisor/WO-…-G8-…/BENCHMARK_MANIFEST.json \
  --outdir results-rental --section production --seed 20261210
python3 dev/supervisor/WO-…-G8-…/run_g8_benchmarks.py \
  --manifest dev/supervisor/WO-…-G8-…/BENCHMARK_MANIFEST.json \
  --outdir results-rental --section stage0 --seed 20261210
```

Per cell: 2 warmup + 5 measured (production), 1 + 5 (Stage0);
integrity (sha256) checked on every run; failures recorded in
runs.jsonl, never discarded. Repeatability gate (§35 of WO):
re-execute a representative subset (≥6 cells across modes) in a
second batch with a different seed into `results-rental-repeat/`
and compare schemas/checksums/variance before accepting.

**NUMA-blind DPL arm (Track 3, WO-NUMA-DPL-PRE-RENTAL-…-1):** the
manifest carries paired blind twins of four aware DPL cells
(`placement: "blind"`, tags `numa-blind`):
`discard-{pylocked,bash}-w1-large-dpl-blind-n4-w14-q2M` and
`plugin-{pylocked,bash}-ml-light-p2g-dpl-blind-n4-w14-q2M`.
Shard count, workers, Q, corpus, payload, and timing boundary are
identical to their aware twins; only enforced placement differs
(no executor affinity/mempolicy, no scanner/indexer/worker
pinning; attestation mode_code 2, report `placement_mode:
"numa-blind"`). Run aware and blind twins back-to-back under the
same THP state to separate distributed-scheduling benefit from
NUMA-locality benefit. Blind is a control mode — its existence
implies nothing about the final DPL architecture.

## 6. Monitoring & stop conditions

Before each section: load < 2×cores, available RAM > 50%, no orphan
benchmark processes (`pgrep -f run_g8_benchmarks` only self).
Stop the batch if: available memory < 25% RAM, sustained swap,
thermal throttle flags in dmesg, any integrity failure (record +
continue other cells only after diagnosing), a process cannot be
reaped, or wall time per run exceeds cell timeout by >3×.
Cleanup is by exact recorded PIDs only (runner kills only its own
direct child on timeout; pipeline grandchildren are reaped by the
frontend/runner teardown — verify with `pgrep -f frun` between cells).

## 7. Reporting

Runner emits `runs.jsonl`, `summary.json` (median/min/max/MAD),
`env.json`. Reports to write from those (never hand-edited numbers):
DRY_RUN_REPORT-equivalent rental tables split into production vs
Stage0, ingest-side vs end-to-end (DPL report totals where present),
speedup/efficiency only where paths are genuinely equivalent
(same workload/size/workers/source kind), with fake-vs-physical
labelling explicit: rental results are physical-NUMA evidence;
dry-run results in this repo are not.

## 8. Mode/path evidence checklist (per cell, automated in runner)

- UMA: `--nodes=1` Bash / `nodes=1` Python in the generated command.
- Legacy: `--nodes=@N` without `FORKRUN_NUMA_INGEST`; Python
  `dpl=False`. No DPL report file.
- DPL: Bash report JSON present with attested Q == cell Q;
  Python pidfile present (DPL ident captured).
- Stage0: binary path + variant fields in every record
  (`stage0_source_commit`).
