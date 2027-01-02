# G8 rental runbook — physical NUMA benchmark execution

Generated/validated against `BENCHMARK_MANIFEST.json` (frozen at
`5ff886a6`; regenerate only via `gen_manifest.py` and re-dry-run
affected cells). **No physical-NUMA conclusions may be drawn from the
fake-NUMA dry run; this runbook is the executable protocol for the
future separately-authorized rental.**

## 0. Preconditions

- Rental host: AWS **C7a.metal-48xl SPOT** instance (owner decision,
  2026-12-28: dual-socket AMD EPYC 9R14 Zen 4, 192 cores/192
  threads presented, 384 GiB RAM class; Ubuntu AMI). NUMA
  presentation (physical nodes exposed by the host's NPS
  configuration: 2/4/8) is measured by diag; logical node counts
  @2/@4/@8 are selected empirically per NUMA mode in Phase 0.5
  (§1b). sudo for package install and THP only (no governor,
  boot-param, or cache tuning changes; THP flip is the documented
  babysitter §2 Step 0 exception).
- **Spot economics govern the whole protocol:** instances can be
  terminated with ~2 min warning at any time; AWS bills per minute
  (~$3.6/hr class). There is no fixed campaign clock — work runs in
  strict priority order (§5), results are checkpoint-pushed every
  ≤5 min by daemon (§9), every batch is resumable from its
  done-set, and lower tiers are owner-optional fill. The owner may
  stop the instance after any phase; wrap-up (§7) is executable
  from pushed results at any point.
- Repo checked out at the rental-start commit (record `git rev-parse
  HEAD` in ARTIFACT_MANIFEST; any newer commit requires re-dry-running
  affected cells and recording the delta). The commit MUST include
  **`8071a0f4`** (WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1:
  DPL claim-capacity fix for L logical shards over P physical nodes;
  `python/tests/test_dpl_overcommit.py` passes 14/14 including Python
  and Bash @8-over-4) and the G8 resource-safety guards in this tree.
- **Baseline refresh (2026-12-30/31, commit `f7256b25`):** after
  integrating Fallow coalescing and changing the physical-Fallow default
  to **8 MiB**, affected multi-node production cells and the pipe subset
  were re-measured with `FORKRUN_FALLOW_QUANTUM` unset (see
  `REFRESH_8M_REPORT.md`, `results-refresh8m-*`,
  `fulldry_cell_rates.json`). Ensure `FORKRUN_FALLOW_QUANTUM` and
  `FORKRUN_FALLOW_TELEMETRY` are **unset** in every launch shell/tmux
  session (or record any deliberate override in STATUS); unset quantum
  means the 8 MiB default. `BENCHMARK_MANIFEST_RENTAL.json` is still the
  pre-rental placeholder and must be regenerated on the rental box from
  the refreshed rates; its preview fixture live set is ~130 GiB (fits
  the 384 GiB C7a class 40% budget, not the dev host).
- **Perf profiling prerequisites (Phase 1b):** setup installs `perf`
  (`linux-tools` for the running kernel) and clones the pinned FlameGraph
  checkout (`~/FlameGraph` at `41fee1f99f9276008b7cd112fca19dc3ea84ac32`,
  or pass `--flamegraph-dir`/`G8_FLAMEGRAPH_DIR`; babysitter §2). The
  Phase 1b tooling (`diag/perf_flamegraph.py` +
  `diag/pregenerate_fixtures.py`) probes PMU access; if recording is
  blocked, record `SKIPPED — PERF UNAVAILABLE` in STATUS and continue —
  never fabricate a profile.
- Stage0 tree is present at this commit (`stage0/` subtree verified
  byte-identical to `acdfa285` — FULLDRY review correction; earlier
  text saying "absent, separate WO" was stale). Build it per §3. If a
  future commit removes it, Stage0 legs record
  `not-implemented-at-commit` instead of inventing variants.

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

Stop/go-no-go from preflight: 0 online nodes; `set_mempolicy` probe
not `ok` (EPERM/seccomp makes aware DPL cells affinity-only —
`mempolicy_ok=0` — and therefore NOT valid NUMA-aware evidence; stop
and escalate unless the owner explicitly re-scopes to blind/pinonly);
`RLIMIT_NOFILE` below the runtime guard budget for the planned workers
(conservative `open + 6*workers + 8*nodes + 64`; preflight prints exact
w192/w384 requirements — the guard fails before forking and never
auto-raises); available memory or cgroup limit yields a 40% fixture
budget below the selected manifest live set; scratch/fixture storage
free bytes or inodes below preflight estimate; THP effective state does
not match the tier being claimed; swap pressure sustained; load from
unrelated tenants that cannot be excluded (record it, proceed only if
load < 2). On a bare-metal Nitro host there are no co-tenants;
steal-time from diag still recorded. Record instance identity (IMDSv2
instance-id/type) and launch the checkpoint daemon (babysitter §1 step
5) before any measurement.

Rental prep (WO-NUMA-DPL-RENTAL-PREP-1 + WO2 resource hardening): run
the scripted preflight first — it records
identity/topology/memory+cgroup/40% fixture budget/set_mempolicy
probe/RLIMIT_NOFILE budget/THP effective+writable/scratch+inode
hard limits + advisory quota visibility/toolchain/strategy in one pass:

```sh
bash dev/supervisor/WO-…-G8-…/rental_preflight.sh 2>&1 | tee preflight.log
```

**THP first:** enable `enabled=always` and `shmem_enabled=always`
before preflight/diag (babysitter §2 Step 0) — the STREAM ceiling
and every memfd-backed cell are measured under the final THP
state, never re-measured after a flip. The runner enforces
`--thp-expected <always|madvise|never>` (or `G8_THP_EXPECTED`):
both `enabled` and `shmem_enabled` effective values must match, and a
mismatch refuses before fixture generation/outdir creation. env.json
records requested/effective/writable; a no-THP tier must pass
`--thp-expected madvise`/`never` and cannot be faked. If sysfs is not
writable, record that and skip the optional no-THP tier (do not flip
silently).

Tier-0 diagnostic pack (`diag/rental_diag.py`, WO-NUMA-DPL-RENTAL-PREP-2
+ WO2) runs immediately after preflight and is the single
authoritative implementation of the first-hour probes: topology/SMT/DMI
/VM detection, kernel confounders (`numa_balancing`, THP
effective+shmem+writable, governor, CPU steal), shared
`resource_guard.environment_capture()` (available memory + cgroup,
allowed CPU/mem lists, `RLIMIT_NOFILE`, `set_mempolicy` probe), disk
free bytes/inodes/backing fs/advisory best-effort quota per probe dir,
`copy_file_range`/`sendfile`/read+pwrite rung probes per filesystem,
the placement-audit self-test (`diag/placement_audit.py`), and the
memcpy STREAM ceiling (`diag/stream_ceiling.py`, skip with `--quick`).
`rental_preflight.sh` delegates to it; do not re-implement any probe
inline in the babysitter session.

```sh
python3 dev/supervisor/WO-…-G8-…/diag/rental_diag.py \
  --probe-dirs /dev/shm,/tmp,$HOME \
  --json-out diag.json 2>&1 | tee diag.log
```

Branch decisions from diag.json (recorded before any cell runs):
NPS node count → manifest `--phys-nodes`; `set_mempolicy_probe`
must be `status=ok` for aware DPL (otherwise stop — aware rows become
affinity-only, see runbook §0/§1; blind/pinonly would be a re-scoped
campaign only); `numa_balancing=1` → placement claims need the audit
(pages may migrate mid-run; if the babysitter disables balancing, that
is a deliberate recorded tuning change, applied once before all cells,
never mid-campaign); CFR rung result → whether file-input zero-copy
cells exercise `copy_file_range` or fall back to splice (both honestly
attested in-cell; pipe input is always splice-served by construction —
never report a pipe cell as `copy_file_range`); THP
effective+shmem must match the primary tier; VM/steal evidence → vCPU
placement caveat on every physical-NUMA statement in the report.

## 1b. Topology: physical presentation + empirical logical selection

Rental shape (owner decision, 2026-12-28): AWS **C7a.metal-48xl
spot** — dual-socket EPYC 9R14 (Zen 4), 192c/192t presented. The
host's NPS configuration decides the physical presentation
(per-socket NPS1/2/4 × 2 sockets = 2, 4, or 8 physical nodes);
diag (§1) reports cpulists/distances. Logical sharding beyond
physical (`@N` with N > physical count) cycles physicals via
`build_numa_map` — it changes executor/scanner counts and
coordination granularity without adding locality domains.

**Selection procedure (Phase 0.5, babysitter §4):** spot-test
discard + yyjson × {legacy, DPL-aware, DPL-ZC} × {@2, @4, @8} at
w=192, reps=3, runtime-targeted sizes (~15 min). Choose per mode:
primary = discard median; counts within 2% of best resolve to the
smaller count; if yyjson disagrees >5%, prefer the discard winner
and record the yyjson delta. Blind pairs with aware at the chosen
DPL count in the main suite. The final manifest is regenerated
with `--dpl-nodes`/`--legacy-nodes` set to the winners (§2/§3) and
both choices recorded in STATUS.md with the spot medians.
**Integrity disqualification (updated after WO1 fix `8071a0f4`):**
the earlier FULLDRY observation that DPL with logical nodes > physical
nodes fails integrity was fixed in `8071a0f4` (`distributed_pwrite_lazy.c`
sized claim capacity for the terminal out-of-range allocation of each
logical executor; `test_dpl_overcommit.py` proves @8-over-4 on both
frontends, 14/14). Logical-over-physical overcommit is therefore
EXPECTED to pass; a spot cell that fails integrity is disqualified for
that mode and is a regression signal to record and escalate (never
select it on throughput). If @8 fails at physical==8 (identity) or all
counts fail for a mode, stop and escalate before Phase 2. Counts above
physical remain logical/executor-granularity configurations, not
additional locality domains (label them as such).

**Interpretation caveats (state in every claim):** (a) logical
counts above the physical count measure executor/threading effects,
not locality — label cells with physical vs logical counts;
(b) if diag shows 8 physical nodes, @8 IS physical and @2/@4 are
subset configurations (first 2/4 nodes) — label distinctly;
(c) inter-socket behavior IS in scope on this dual-socket host
(unlike the earlier single-socket plan), but NPS domains remain
partitions within the host presentation diag reports — quote
diag's distances, not assumed socket boundaries.

## 2. Topology adaptation (deterministic + empirical selection)

From preflight `online` parse node list `NODES` (never assume 0..k):

- UMA control: unchanged (`--nodes=1` Bash / `nodes=1` Python).
- Physical count P = |NODES| (2/4/8 on C7a). Logical counts for
  DPL-mode and legacy-mode cells are MEASURED choices from the
  Phase 0.5 spot test (§1b), applied at regen via
  `--dpl-nodes`/`--legacy-nodes` (defaults = P). Explicit
  logical-spot cells already in the supplement keep their counts.
- Regenerate spot manifest → run spot test → regenerate final
  manifest (`--cores 192 --phys-nodes <P> --dpl-nodes <X>
  --legacy-nodes <Y> --runtime-target --rates
  fulldry_cell_rates.json --rate-scale <rental STREAM payload /
  47.23 dev> --target-s 5`); diff against the committed manifest,
  record diff + sha256 + chosen counts in STATUS.md. Workload
  definitions, reps, and validation do not change.
- Fixture live-set guard: `gen_manifest.py --rental/--spot-test` and
  `run_g8_benchmarks.py` enforce a **40% of available memory** budget
  (min of `/proc/meminfo` MemAvailable and the tightest finite
constraint along the process's cgroup v2/v1 ancestor hierarchy,
limit-current). Over
  budget is a hard refusal before writing a manifest or generating
  fixtures, with a suggested `--target-s`; it never resizes silently
  and never auto-raises limits. If it refuses, regenerate with the
  suggested smaller target (or lower `--rate-scale`) and record which.
  **C7a note (dry-run tested):** the refreshed-rates preview at
  `--cores 192 --target-s 5 --rate-scale 1.0` is already ~130 GiB
  (40% budget on a 384 GiB host is ~150 GiB); higher rate-scale at
  target-s 5 hits the bucket cap and can exceed it (scale 1.5 → ~149 GiB,
  scale 2 → ~183 GiB, scale 8 → ~331 GiB). Because bucket quantization
  makes the linear `suggested_target_s` non-convergent near the cap,
  prefer lowering `--rate-scale` (keep `--target-s 5`, try 1.0 first,
  then halve/increase as needed) until the guard accepts; record every
  refused and accepted invocation plus `fixture_live_gib` and manifest
  sha256 in STATUS. The Phase 0.5 spot-test manifest is separate and
  fits (80 GiB even at high scale: W1-t40g + ML-MEDIUM-t40g). At 192
  cores the STREAM ratio overstates cell scaling (FULLDRY Finding 6
  class); the hour-1 smoke verifies rep times land in 2–10 s, adjust
  `--rate-scale` once if off by >2× (still within the memory guard).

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

**Ubuntu substrate strategy (decision tree; preflight prints the
recommended branch):**

1. `/usr/include/bash/config.h` present → native build as above.
2. Else if apt has a bash-headers package (`bash-builtins` or
   equivalent on Ubuntu 26.x) → install, then native build.
3. Else shipped prebuilt artifacts: transfer
   `python/forkrun/libforkrun_python.so` +
   `python/forkrun/_forkrun_cleanroom` from the dev host (sha256
   recorded in the rental-prep report; max GLIBC requirement 2.38,
   satisfied by Ubuntu 26.x glibc ≥ 2.40). Verify load + one smoke
   cell before trusting. Bash path never needs a build (embedded
   loadables; canonical manylinux builds have GLIBC ≤ 2.28).
4. Else build inside a Fedora container (docker/podman +
   `bash-devel`), mirroring CI's python-check job.

Rental manifest supplement: the committed
`BENCHMARK_MANIFEST_RENTAL.json` (247 cells, runtime-targeted at
dev-host rates, rate-scale 1.0 placeholder) targets the single-socket
128-thread plan. **Regenerate on the rental box from the diag
topology before Phase 1**, with runtime-targeted sizing scaled by
the measured STREAM ratio (rental `payload_GBps_sum` / 47.23 dev),
and record the diff + sha256:

```sh
# 1) spot test first (Phase 0.5): choose @2/@4/@8 per mode
python3 dev/supervisor/WO-…-G8-…/gen_manifest.py \
  --spot-test --cores 192 --rates $G8/fulldry_cell_rates.json \
  --rate-scale <rental_GBps/47.23> --target-s 5 \
  --out BENCHMARK_MANIFEST_RENTAL_SPOT.json
# 2) final rental manifest with measured winners
python3 dev/supervisor/WO-…-G8-…/gen_manifest.py \
  --rental --cores 192 --phys-nodes <diag physical count> \
  --dpl-nodes <spot winner> --legacy-nodes <spot winner> \
  --runtime-target --rates $G8/fulldry_cell_rates.json \
  --rate-scale <rental_GBps/47.23> --target-s 5
python3 dev/supervisor/WO-…-G8-…/gen_manifest.py   # default: 148-cell base, byte-identical
```

## 4. Fixtures

The runner generates deterministic fixtures (block-repeat pattern,
content hash recorded per fixture in runs.jsonl + ARTIFACT_MANIFEST),
ONLY for the selected cells. Before any fixture write, runner preflight
checks: THP expected/effective gate; conservative FD budget; 40%
fixture-memory budget (incl. cgroup); scratch outdir free bytes/inodes
+ advisory best-effort quota (quota(1) output is recorded with
`quota_enforced=false`/`quota_policy=advisory_best_effort_only` and does
NOT make the hard ok decision; actual write EDQUOT aborts loudly with
path/resource diagnostic); and non-tmpfs placement dirs (`G8_FIXTURE_DIR_BLOCK`)
storage. A write failure (EDQUOT/ENOSPC/EMFILE) aborts loudly naming
the path and resource instead of leaving a partial batch:

```sh
G8_FIXTURE_DIR=$PWD/g8-fixtures python3 \
  dev/supervisor/WO-…-G8-…/run_g8_benchmarks.py \
  --manifest dev/supervisor/WO-…-G8-…/BENCHMARK_MANIFEST.json \
  --outdir results-rental --section production --cells <one fast cell>
```

(fixture generation happens on first use per selected
workload/size; verify printed hash prefixes against
ARTIFACT_MANIFEST.json from the dry run before measuring). Content
hashes are xxh3_128 (py-xxhash or `xxhsum -H3`; sha256 fallback) —
recorded values are only comparable within one algorithm (`hash_alg`
in env.json). Fixture hashes are sidecar-cached by stat identity and
spot-recomputed after `G8_HASH_SPOTCHECK_S` (default 3600 s) or on
stat mismatch; `G8_FIXTURE_REHASH=1` forces full recomputation. Do NOT
revert to re-hashing all fixtures per invocation (~2 min/batch at
sha256 speeds; measured in the FULLDRY dry run, 2026-12-26).

`env.json` captures the preflight evidence: THP
requested/effective/writable, memory available + 40% budget + cgroup,
FD preflight requirement, scratch/fixture/ML storage free/inodes +
advisory quota metadata (not enforced), `set_mempolicy` probe, allowed CPU/mem lists, `RLIMIT_NOFILE`, and
`G8_MLBENCH_TMPDIR` free space/quota when set. The same runner
preflight checks the ML corpus directory (shared `G8_MLBENCH_TMPDIR` or
`outdir/tmp/mlbench`) for enough free bytes/inodes for every requested
`ml_*` variant at 5M records plus overhead, refusing before any corpus
or bench work; existing corpus bytes count toward the budget. The
shared helpers live in `resource_guard.py` (single implementation used
by gen_manifest, runner, rental_diag, preflight).

## 5. Execution (exact order)

**THP ordering (owner direction, G8): run the THP=always tier FIRST**
(`enabled=always`, `shmem_enabled=always` — record both in env.json),
including the plugin/discard ceiling cells where THP matters most
(memfd PMD backing; dry-run reference: `frun -s :` ceiling roughly
2.8 → 4.2 GB/s with THP on). Pass `--thp-expected always` on primary
batches so a mislabeled/mid-flip environment fails closed; no-THP
runs pass `--thp-expected madvise` or `never`. Run any no-THP tier
**last**, only if rental time remains — never let a no-THP rerun
consume time needed for the THP tier. Never flip THP mid-batch:
env.json is per-outdir, so a mid-batch flip would silently mix tiers
in one results file (the `--thp-expected` gate also refuses the
mismatch). Flip only between outdirs and restore under a trap.

Run sections sequentially (runner shuffles cells within a section by
seed; never concurrent). **Spot economics replace the clock:** AWS
bills per minute and the instance can vanish any time; there is no
T+8/T+10 budget. Work runs in strict priority order (below);
checkpoint-pushes happen every ≤5 min by daemon (§9); every batch
is resumable from its done-set, so preemption loses at most one
rep. The owner may stop after any tier — tiers are value-ordered
so truncation never sacrifices the thesis for fill.

| Tier | Phase |
|---|---|
| P0 | Preflight + diag + corpora pregen, **Phase 0.5 node spot test** (§1b), final manifest regen, smoke cells, checkpoint daemon live |
| P1 | **Stage0 tests** — full `stage0` section (fast, bounded) |
| P1b | **Perf flamegraph profiles + pipelined fixture prefetch** — 4 representative 192-worker workloads ×3 reps; capture first, then fold/render + Phase 2/2b fixture pregen in parallel; ~15–30 min typical, hard cap <1 h |
| P2 | **Comparative forkrun core** — phase-core production cells at chosen node counts (discard ceilings, plugin/yyjson, legacy/DPL/ZC/blind/pinonly) + **pipe-input matrix** (Phase 2b: UMA/legacy/DPL/DZC × file+pipe) |
| P3 | **Resilience** — headline/MTBF kill suites, DPL frontend parity + NUMA recovery + ZC/blind suites, soak300 |
| P4 | **Competitors** (droppable; forkrun-udf/polars/duckdb/rayfast first, pool/executor/hf/serial last, ray final; owner time-boxes) |
| P5 | **Parameter sweeps** — `wscale-*`, then `qsweep2-*`, then headline repeats at optima; truncate from the end |
| P6 | Optional fill (owner-gated): medium cells, no-THP tier, multi-hour soak, thermal soak — skip freely |
| — | Wrap-up (§7): analysis + report + final push; executable from pushed results at any time |

Exact per-phase commands (cell selection, batches, seeds, venv
handling) are in `OPENCODE_BABYSITTER.md` §4. Shape per phase:

```sh
G8=dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1
# Phase 1 stage0, Phase 2 comparative (large/p2g + competitors),
# Phase 4 sweeps -- each its own outdir(s), --cells explicit,
# checkpoint commit+push after every batch (§9).
python3 $G8/run_g8_benchmarks.py \
  --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-stage0 --section stage0 --seed 20261210
```

**Cell-size policy (owner direction, spot update 2026-12-28):**
minimize wasted time under per-minute billing. Every test is
runtime-targeted to ~5 s per rep (§2 regen; buckets 64 MiB–40 GiB),
cooldown defaults to 1 s (discard-ceiling batches pass
`--cooldown-s 2`; the hour-1 decay probe confirms). Decision-grade
conclusions come from targeted cells; cells measuring <2 s/rep
(e.g. discard at the bucket cap on a fast box) are labelled
startup-dominated canaries in the report (babysitter §5 audit
flags them from `elapsed_ns`), never headline conclusions.
**Timing envelope:** DPL cross-process waits (scanner/executor/
input-turn) poll in bounded **50 ms slices** so external aborts and
cross-process condvars are observed (the Bash reactor teardown has
the same ~50 ms quantum). On sub-second cells this appears as ~50 ms
steps; at runtime-targeted ≥2 s (ideally ~5 s) reps it is <2% and not
a defect to "fix" by blind wait changes. Any timing claim from a
<2 s cell must say so; do not infer a regression or scaling law from
one. A stalled cell is bounded by timeout: the runner records
`timeout_snapshot` (descendant state/cmdline/threads/fds) and
`timeout_stderr_tail`, sends SIGINT for protocol-unwind, then SIGKILLs
only exact descendant PIDs after grace — inspect those keys before
suspecting a hang. The
STREAM-ceiling clamp (`clamp(5s × ceil, 10GiB, 25% RAM)`) is
retired as a sizing mechanism — FULLDRY showed it demands
31–64 GiB fixtures because cell rates run ~10× below the ceiling;
per-cell FULLDRY rates × measured STREAM ratio replaced it.
Input coverage is four modes × two input kinds: UMA, legacy NUMA,
DPL, and DZC each measured on regular-file input and on real pipe
input (`--pipe-input` subset, babysitter Phase 2b) — file-only
results do not generalize across the transfer-ladder boundary.
`phase-medium` cells are Phase-6 fill only.

Per cell: 2 warmup + 5 measured (production), 1 + 5 (Stage0);
integrity (sha256) checked on every run; failures recorded in
runs.jsonl, never discarded. Repeatability gate (§35 of WO):
re-execute a representative subset (≥6 cells across modes) in a
second batch with a different seed into `results-rental-repeat/`
and compare schemas/checksums/variance before accepting.

**Transfer / zero-copy interpretation:** file-input ZC attempts the
ladder `copy_file_range → double-splice → pread/pwrite`; CFR into a
memfd can return EXDEV/EOPNOTSUPP (observed locally on tmpfs/ZFS), in
which case chunks honestly fall through and `transfer` +
`zc_fallbacks` attest the rung that actually served. Pipe input is
always serialized splice, never CFR. Do not force CFR, do not assume
"zc" means CFR, and do not label a splice-served run as
`copy_file_range` — read the report's `transfer`/fallback counters.

**Cleanroom fresh-only:** the cleanroom launcher's DPL v1 is
fresh-runs-only with an identity logical→physical map (0..N-1). It does
NOT implement checkpoint/resume or restart-attach; the shared
`_cleanroom_eligible` envelope declines `resume`/`checkpoint_file`
(warn + in-process fallback; pinned by
`test_cleanroom_routes.py::test_resume_never_launches` and
`test_cleanroom_selector.py`). In-process paths (Python/Bash) retain
attach; do not expect cleanroom cells to attach/resume.

**Placement attestation (fail-closed):** aware DPL evidence requires
positive, complete attestation: a `dpl_report` object with required
schema keys `mode="distributed-pwrite-lazy"`, `num_nodes`,
`executor_count`, `placement_degraded` explicitly false, counts
consistent with the expected executors (`selected_nodes`, else
`global_nodes`), and a complete `nodes[]` record for every expected
executor with matching node ids, `started=1`, `affinity_ok=1`, and
`mempolicy_ok=1`. Any executor `mempolicy_ok=0`, any degraded flag, or
any missing/malformed/incomplete node record or report is excluded as
NOT valid NUMA-aware evidence. `analyze_runs.py` excludes these rows
from medians/S10 scoring and lists each cell plus reasons under
`Placement condition exclusions`; the babysitter §5 audit reports the
same (`aware-degraded`). Pin-only rows are EXPECTED to show
`mempolicy_ok=0` by construction (and blind rows no placement
attestation) and are exempt as the intended contrasts. Physical
placement ground truth is the live audit (`placement_audit.py`), never
inferred from fake NUMA.

**Protocol regression gate:** any change touching protocol machinery
(`gen_manifest.py`, `run_g8_benchmarks.py`, `run_ml_bench_tier.py`,
`analyze_runs.py`, `resource_guard.py`, soak/checkpoint scripts,
selectors, evidence schema, or these operating docs) MUST run
`bash $G8/diag/run_protocol_tests.sh` and record its output in the
change report; the wrapper is `set -euo pipefail` and any failure
propagates (never append `|| true`). Tests cover selectors, JSONL
recovery, analyzer integrity/condition filtering, resource guards,
timeout snapshots, ML-corpus repair, and perf-profile selection/fold
(using fake perf/FlameGraph executables so no PMU is required).

**Perf-based flamegraph profiles + pipelined fixture prefetch
(Phase 1b, new):** after Phase 1 and before Phase 2, run
`diag/perf_flamegraph.py` on four representative 192-worker manifest
cells (DPL discard aware, DPL discard blind, legacy NUMA discard, DPL
yyjson plugin; selected by attributes at the chosen node counts) ×3
reps with the same sampling/folding pipeline used by the Fallow WO:
`perf record -F 99 -e cycles --call-graph dwarf,16384 --inherit` →
`perf script` → `stackcollapse-perf.pl` → `flamegraph.pl`, plus per-rep
`perf report --stdio`. Exact commands are in babysitter §4 Phase 1b.
Two-stage pipeline (owner direction): run `--stage record` **first and
alone** (no concurrent heavy jobs, so samples are clean), then run
`--stage fold` concurrently with
`diag/pregenerate_fixtures.py --tags phase-core,phase-pipe` (untimed
fixture/hash prefetch for Phase 2/2b). Both are non-timing jobs; wait
for both before Phase 2 so stack collapsing overlaps fixture
generation and Phase 2 starts with fixtures pre-warmed. Budget <1 h
(typical ~15–30 min). Compact outputs under `results-rental-perf/`:
`summary.json`, `env.json`, `perf/<label>/<label>.cpu.svg`,
`aggregate.folded.gz`, `r<n>/stacks.folded.gz`,
`r<n>/perf.report.self.txt`, `r<n>/meta.json`, `logs/`; raw
`perf.data` lives only under `results-rental-perf/tmp/raw/` and is
removed by fold (never committed). Per-rep validity includes
exit status, DPL attestation (`analyze_runs` fail-closed rule), fold
success, and samples; `summary.json` records perf privilege/paranoid,
THP/topology, and per-rep map/wall timings for reference only —
profiled timings are diagnostic and must never enter headline
throughput tables. Raw fixture pregen uses the same 40%-memory guard;
if it refuses, follow its suggested `--target-s`/manifest action (do
not bypass). If `perf`/PMU probe fails, record `SKIPPED — PERF
UNAVAILABLE` in STATUS and continue without profiles; the background
fixture prefetch can still run and is still useful.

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
benchmark processes (`pgrep -f run_g8_benchmarks` only self);
checkpoint daemon alive (`tmux ls` shows `ckpt`; its log shows a
push within the last interval). On spot termination notice the
daemon final-pushes and writes PREEMPTED.txt — after that, start
no new batches; relaunch protocol is babysitter §8.
**Orphan forkrun audit (measured, Dec 2026):** `pgrep -f frun` must
show no leftover processes between phases — kill by exact PID only.
Zombied frun processes from interactive sessions depressed Bash
discard-DPL harness cells by >2× while standalone shapes masked it
(post-R5 dry run, POSTR5_DRYRUN_20261221.md addendum). Audit before
EVERY phase, not just at rental start.
Stop the batch if: available memory < 25% RAM, sustained swap,
thermal throttle flags in dmesg, any integrity failure (record +
continue other cells only after diagnosing), a process cannot be
reaped, or wall time per run exceeds cell timeout by >3×.
Cleanup is by exact recorded PIDs only (runner kills only its own
direct child on timeout; pipeline grandchildren are reaped by the
frontend/runner teardown — verify with `pgrep -f frun` between cells).

## 7. Reporting

Runner emits `runs.jsonl`, `summary.json` (median/min/max/MAD),
`env.json` (incl. THP expected/effective/writable, memory+cgroup,
FD/scratch/fixture preflight, mempolicy probe, allowed lists). The
analyzer (`diag/analyze_runs.py`, prep-2 + WO2) turns those into the
per-cell tables, excludes aware DPL rows with failed mempolicy and
lists them explicitly, and scores the §10 criteria as written — run
it at wrap-up and paste its output into the report skeleton
(`diag/REPORT_SKELETON.md`); never hand-edit numbers. Before
committing any protocol/doc change, run the validation wrapper:

```sh
bash dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/diag/run_protocol_tests.sh
```
Reports to write from those (never hand-edited numbers):
DRY_RUN_REPORT-equivalent rental tables split into production vs
Stage0, ingest-side vs end-to-end (DPL report totals where present),
speedup/efficiency only where paths are genuinely equivalent
(same workload/size/workers/source kind), with fake-vs-physical
labelling explicit: rental results are physical-NUMA evidence;
dry-run results in this repo are not. Include the Phase 1b perf
profile summary and aggregate SVG paths as qualitative/diagnostic
evidence (sampling/profiling overhead is not a throughput result),
and cite `results-rental-perf/summary.json` for per-rep validity and
sample counts.

## 8. Mode/path evidence checklist (per cell, automated in runner)

- UMA: `--nodes=1` Bash / `nodes=1` Python in the generated command.
- Legacy: `--nodes=@N` without `FORKRUN_NUMA_INGEST`; Python
  `dpl=False`. No DPL report file.
- DPL: Bash report JSON present with attested Q == cell Q;
  Python pidfile present (DPL ident captured); on aware rows every
  executor `mempolicy_ok=1` and `placement_degraded=false` (otherwise
  excluded as affinity-only); `transfer`+`zc_fallbacks` label the
  actual rung (CFR vs splice vs pread).
- Environment: per-outdir `env.json` records THP
  expected/effective/writable, memory+cgroup, fd/scratch/fixture
  preflight, mempolicy probe, allowed lists; a timeout record carries
  `timeout_snapshot`/`timeout_stderr_tail`/`unwind`.
- Stage0: binary path + variant fields in every record
  (`stage0_source_commit`).
- ML tier (`mlbench` mode): bench CSV rows preserved in evidence
  (`mlbench.rows`: records/s verbatim + derived MB/s, corpus
  sha256, source hashes); headline rate is the bench's own
  in-process timing, wrapper wall is metadata only.
- Perf/flamegraph profiles (Phase 1b): `results-rental-perf/summary.json`
  records commit, selected cell ids/attrs, node/worker/Q, perf
  event/frequency/call-graph/privilege/paranoid, THP/topology env,
  per-rep rc/map/wall/samples/errors/warnings, raw perf.data
  size+sha256 (raw file itself in `tmp/`, removed by fold); aggregate
  SVG + folded stack archives + per-rep `perf report` text under
  `results-rental-perf/perf/<label>/`. A profile with missing/invalid
  DPL attestation or failed fold is invalid (reported, never used as
  placement evidence).

## 9. Babysitting with an on-rental opencode instance

An optional operator bootstrap (`rental_startup.sh`, same G8 directory) can
prepare a fresh Ubuntu 24.04 box before starting OpenCode manually:
packages, THP/perf_event_paranoid/nofile limits, `/mnt/ramdisk` tmpfs,
full-history clone with git push auth, substrate/UDF build, pinned
FlameGraph, latest OpenCode install, plus `~/rental-startup.env` and
`~/rental_initial_prompt.md`. It intentionally leaves preflight/diag,
STATUS.md, checkpoint daemon, competitor venv/corpora pregen, and all
measurement phases for the on-rental OpenCode instance.

**The executable version of this section is `OPENCODE_BABYSITTER.md`
(same directory)** — a self-contained manual for the on-rental
opencode instance: clone/token setup, apt/THP/substrate preparation
with the decision tree, exact per-phase commands with cell-selection
helpers, integrity checks, the per-phase commit+push checkpoint
protocol, a STATUS.md template, troubleshooting, and wrap-up. If
this section and that file ever disagree, the babysitter file wins
for operational detail and this runbook wins for protocol policy.

The rental is managed by an opencode clone checked out at the
rental commit (full history clone — the release gate’s frozen
check reads git log):

1. Install opencode + a repo-scoped fine-grained GitHub token on
   the box; test `git push` during preflight.
2. Launch every phase inside tmux (survives agent-session death):
   `tmux new-session -d -s g8 'python3 …/run_g8_benchmarks.py …'`.
3. Poll `runs.jsonl` between phases: integrity failures, missing
   attestation/report evidence, freq/thermal trend. Investigate
   anomalies *between* phases, never by killing a runner mid-cell
   except via its own timeout paths.
4. **Checkpoint rule (spot):** `diag/spot_checkpoint.sh` daemon
   commits+pushes every ≤5 min (STATUS.md + outdir evidence files,
   never tmp/ scratch) and immediately on spot termination notice.
   Manual push also at every logical break. The rental disk is
   ephemeral, GitHub is the archive — unpushed = lost. STATUS.md
   (with active batch in the Batch log) is part of every push, so
   a relaunched instance resumes from git state alone.
5. Sleep breaks: safe anywhere between cells (resume = same
   outdir + same seed; completed reps are skipped).
6. Hard rules: no THP flips mid-outdir; no concurrent sections;
   priority order is law (§5) — unfinished cells are recorded
   as not-run, never rushed; the owner may stop after any tier.

## 10. Pre-registered decision criteria (written before rental)

These thresholds were fixed at prep time (WO-NUMA-DPL-RENTAL-PREP-2).
The rental report must score against them as written; moving a
threshold after seeing data invalidates the criterion, and the
report must say so if it happens.

1. **Locality pays?** Blind-vs-aware median delta on the paired
   discard @phys cells. |Δ| < 2% ⇒ on this topology (expected NPS1)
   DPL's measured benefit is distributed scheduling, not locality;
   state that, and do not claim a locality win. Δ ≥ 5% favouring
   aware ⇒ locality is a real, sized effect; report the number.
   Between: inconclusive at this node count; NPS4/8-node data would
   be needed (state, don't speculate).
2. **Ceiling headroom.** Headline DPL rate as % of the diag STREAM
   parallel payload ceiling. ≥80% ⇒ ingest path is near the move
   ceiling; further ingest optimization is not the lever. <50% ⇒
   headroom exists; name the next suspect from cell evidence
   (attestation rung, Q sweep shape, worker scaling knee).
3. **Zero-copy rung reality.** If diag + in-cell attestation show
   CFR never fires on the rental filesystem, ZC results are splice
   results and must be labelled as such. A `sendfile` rung is added
   only if the diag probe shows sendfile beating read+pwrite there
   (locally it did not: tmpfs 4216 vs 3496 MB/s sendfile ahead,
   ZFS 3653 vs 4661 behind — filesystem-dependent, hence measured,
   not assumed).
4. **Input placement.** Block-warm vs tmpfs delta on the paired
   discard cells. >10% ⇒ tmpfs headline cells flatter file paths;
   block numbers become the headline for file input. Cold-vs-warm
   >25% ⇒ page-cache state dominates and every file cell needs its
   cache state stated (runner records it per run regardless).
5. **SMT.** synth-memcpy vs synth-compute across w=cores and
   w=2·cores (worker-scaling cells). If compute gains from SMT but
   memcpy does not, oversubscription advice differs per payload
   class; say which class each headline payload is in.
6. **Discard vs DPL on real hardware.** If mature discard/legacy
   paths match or beat DPL at equal workers on this topology, DPL's
   claim narrows to whatever axis it actually wins (workers
   >cores, Q behaviour, higher-node-count readiness) — report the
   narrowing, don't bury it.
7. **Placement ground truth.** Where an audit ran, throughput
   locality claims must agree with audited page node counts. If
   they disagree, the audit wins and the discrepancy is a finding
   (e.g. balancing migration), not a rounding error.
