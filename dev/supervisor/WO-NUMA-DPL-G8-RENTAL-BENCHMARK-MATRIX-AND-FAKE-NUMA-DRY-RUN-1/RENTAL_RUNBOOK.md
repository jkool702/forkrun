# G8 rental runbook — physical NUMA benchmark execution

Generated/validated against `BENCHMARK_MANIFEST.json` (frozen at
`5ff886a6`; regenerate only via `gen_manifest.py` and re-dry-run
affected cells). **No physical-NUMA conclusions may be drawn from the
fake-NUMA dry run; this runbook is the executable protocol for the
future separately-authorized rental.**

## 0. Preconditions

- Rental host: EPYC 9575F, single socket, 64 Zen 5 cores / 128
  threads (owner plan, Dec 2026: ~10–12 h rental — this runbook's
  clock is written against 10 h). NUMA node count follows the BIOS
  NPS setting (NPS1=1, NPS2=2, NPS4=4 within the socket; §1b
  branches). sudo for package install only (no tuning changes: no
  governor, THP, boot-param, or cache changes).
- Repo checked out at the dry-run commit (record `git rev-parse HEAD`
  in ARTIFACT_MANIFEST; any newer commit requires re-dry-running
  affected cells and recording the delta).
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

Stop if: 0 online nodes; available memory < 8× the largest fixture;
swap pressure sustained; load from unrelated tenants that cannot be
excluded (record it, proceed only if load < 2). A single online
node (NPS1) is **not** a stop condition on the 9575F — proceed per
§1b and label topology-dependent cells accordingly.

Rental prep (WO-NUMA-DPL-RENTAL-PREP-1): run the scripted preflight
first — it records identity/topology/THP/toolchain/strategy in one
pass:

```sh
bash dev/supervisor/WO-…-G8-…/rental_preflight.sh 2>&1 | tee preflight.log
```

**THP first:** enable `enabled=always` and `shmem_enabled=always`
before preflight/diag (babysitter §2 Step 0) — the STREAM ceiling
and every memfd-backed cell are measured under the final THP
state, never re-measured after a flip.

Tier-0 diagnostic pack (`diag/rental_diag.py`, WO-NUMA-DPL-RENTAL-PREP-2)
runs immediately after preflight and is the single authoritative
implementation of the first-hour probes: topology/SMT/DMI/VM
detection, kernel confounders (`numa_balancing`, THP, governor, CPU
steal), `copy_file_range`/`sendfile`/read+pwrite rung probes per
filesystem, the placement-audit self-test (`diag/placement_audit.py`),
and the memcpy STREAM ceiling (`diag/stream_ceiling.py`, skip with
`--quick`). `rental_preflight.sh` delegates to it; do not re-implement
any probe inline in the babysitter session.

```sh
python3 dev/supervisor/WO-…-G8-…/diag/rental_diag.py \
  --probe-dirs /dev/shm,/tmp,$HOME \
  --json-out diag.json 2>&1 | tee diag.log
```

Branch decisions from diag.json (recorded before any cell runs):
NPS node count → manifest `--phys-nodes`; `numa_balancing=1` →
placement claims need the audit (pages may migrate mid-run; if the
babysitter disables balancing, that is a deliberate recorded tuning
change, applied once before all cells, never mid-campaign); CFR
rung result → whether zero-copy cells exercise the top rung on this
filesystem or the splice fallback (both honestly attested in-cell);
VM/steal evidence → vCPU placement caveat on every physical-NUMA
statement in the report.

## 1b. Topology branches (9575F single socket; NPS per diag)

Rental shape (owner plan, Dec 2026): **single-socket EPYC 9575F**,
64 Zen 5 cores / 128 threads. The BIOS NPS setting decides the
presented topology — diag (§1) reports it; the manifest is
regenerated on-box to match (`--cores 128 --phys-nodes <diag>`,
§3) before any measurement. Branches:

- **NPS1 (1 node):** one physical node. `@2`/`@4` cells become
  logical-sharding cells mapped round-robin onto the single
  physical node (`_numa.build_numa_map`): they measure sharding
  granularity with no inter-node locality in play. Blind-vs-aware
  placement deltas are expected ~0 — that is a legitimate
  measurement (score §10.1 as written against the actual
  topology), not a failed rental. Label every topology-dependent
  cell with the NPS setting in the report.
- **NPS2 (2 nodes):** physical = `@2` (`nodes="0,1"`, one node per
  half-socket/CCD group); logical `@4` = two shards per physical
  node. Closest analog to the original NPS1-dual-socket plan.
- **NPS4 (4 nodes):** physical = `@4`; `@2` becomes a subset
  configuration (first 2 of 4 nodes). Label distinctly; do not
  treat subset cells as the same experiment as full-topology ones.

**Scope limit (FULLDRY review correction):** NPS2/NPS4 on this
single-socket part are *intra-socket* NUMA domains (CCD/L3-locality
partitions). This rental cannot establish inter-socket scaling,
cross-socket fabric locality, or dual-socket behavior. If the goal
is specifically two-socket validation, the rental spec itself must
change — record the owner's decision in STATUS.md before Phase 1.
NPS1 (1 node) provides no inter-node locality comparison at all:
blind-vs-aware deltas ~0 are the expected, legitimate result there.

In all branches: never change BIOS/NPS mid-rental; record the
setting, distances, and per-node cpulists in env.json/preflight
and state it on every physical-NUMA claim in the report.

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
- Large size rule: §5 minimum-work rule (`clamp(5 s × diag STREAM
  ceiling, 10 GiB, 25% of RAM)`, floor raised from the original
  4 GiB after dry runs showed startup dominance); record the
  chosen value + rule inputs.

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
`BENCHMARK_MANIFEST_RENTAL.json` (244 cells, runtime-targeted at
dev-host rates, rate-scale 1.0 placeholder) targets the single-socket
128-thread plan. **Regenerate on the rental box from the diag
topology before Phase 1**, with runtime-targeted sizing scaled by
the measured STREAM ratio (rental `payload_GBps_sum` / 47.23 dev),
and record the diff + sha256:

```sh
python3 dev/supervisor/WO-…-G8-…/gen_manifest.py \
  --rental --cores 128 --phys-nodes <diag node count> \
  --runtime-target --rates $G8/fulldry_cell_rates.json \
  --rate-scale <rental_GBps/47.23> --target-s 5
python3 dev/supervisor/WO-…-G8-…/gen_manifest.py   # default: 148-cell base, byte-identical
```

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
printed hash prefixes against ARTIFACT_MANIFEST.json from the dry
run before measuring). Content hashes are xxh3_128 (py-xxhash or
`xxhsum -H3`; sha256 fallback) — recorded values are only comparable
within one algorithm (`hash_alg` in env.json). Fixture hashes are
sidecar-cached by stat identity and spot-recomputed after
`G8_HASH_SPOTCHECK_S` (default 3600 s) or on stat mismatch;
`G8_FIXTURE_REHASH=1` forces full recomputation. Do NOT revert to
re-hashing all fixtures per invocation (~2 min/batch at sha256
speeds; measured in the FULLDRY dry run, 2026-12-26).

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
seed; never concurrent). **10 h clock budget (hard caps; planning
against a 10 h rental — a 12 h rental's extra time is buffer, never
scope):** measurement stops at **T+8 h**, wrap-up complete by
**T+10 h**. The runner is resumable per outdir (done-set skipping),
so breaks between phases cost nothing. Owner priority order
(Dec 2026) — **stage0 → comparative benchmarks → resilience →
parameter sweeps** — with commit + push after *every batch* (§9):

| Clock | Phase (priority) |
|---|---|
| 0:00–1:00 | Preflight (§1/§1b/§3), Tier-0 diag, manifest regeneration, fixtures (first-use), smoke cells |
| 1:00–1:45 | **1. Stage0 tests** — full `stage0` section (23 cells) |
| 1:45–5:30 | **2. Comparative benchmarks** — production `large`/`p2g` high-throughput modes (discard ceilings, plugin/yyjson, legacy/DPL/ZC/blind) + `histml-comp-*` competitors (ray last, time-boxed); `medium` excluded (fill only). Includes the **pipe-input matrix**: discard/plugin `large` subset re-run with `--pipe-input` so UMA, legacy NUMA, DPL, and DZC are each measured on file *and* pipe input |
| 5:30–7:15 | **3. Resilience testing** — headline/MTBF kill suites, DPL frontend parity + NUMA recovery + ZC/blind suites, soak exactness (babysitter Phase 3 commands) |
| 7:15–8:00 | **4. Parameter sweeps** — `wscale-*`, then `qsweep2-*`, then headline repeats at optima; truncate from the end, cut first under pressure |
| 8:00–10:00 | Wrap-up: analysis (§7), report, final push. No new measurement after T+8 |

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

**Cell-size policy (owner direction, Dec 2026):** forkrun targets
massive streams (AI/ML training-data pipelines are the headline use
case: sustained throughput + resilience over hours-long streams,
not startup latency). The 256 MiB `medium` cells are
startup-dominated (sub-second runs; the 2 s inter-rep cooldown
exceeds the measured work) — treat them as smoke/regression
canaries. On this 10 h rental they are excluded from the
comparative phase by design (fill only, after sweeps); protect
≥2 GiB cells (`p2g`, `large`) and the resilience phase;
decision-grade conclusions come from sustained large cells.

**Minimum-work sizing rule (owner direction):** no toy inputs —
every decision-grade cell needs ≥3 s of real work per measured
rep (target ~5 s) at the rate diag measured on the rental box.
Before Phase 2, project from the Tier-0 STREAM ceiling:
`large_bytes = clamp(5 s × ceil_Bps, 10 GiB, 25% of RAM)` (`ceil_Bps`
= `stream_ceiling.parallel.payload_GBps_sum` × 1e9 from diag.json;
FULLDRY caution: literal application demanded 31–64 GiB fixtures
since cell rates run ~10× below the STREAM ceiling — treat as a
sanity bound, see TIMING_REPORT Finding 6) —
if the committed 10 GiB projects under 3 s/rep on Zen 5, bump
`SIZES["large"]` in `gen_manifest.py` on-box during manifest
regeneration (§3) and record the change; fixtures regenerate
untimed. `p2g` (2 GiB) cells measuring <2 s/rep are labelled
startup-dominated canaries in the report (the babysitter §5
audit flags them from `elapsed_ns`); they are never headline
conclusions. Input coverage is four modes × two input kinds:
UMA, legacy NUMA, DPL, and DZC each measured on regular-file
input and on real pipe input (`--pipe-input` subset, babysitter
Phase 2b) — file-only results do not generalize across the
transfer-ladder boundary.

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
`env.json`. The analyzer (`diag/analyze_runs.py`, prep-2) turns
those into the per-cell tables and scores the §10 criteria as
written — run it at wrap-up and paste its output into the report
skeleton (`diag/REPORT_SKELETON.md`); never hand-edit numbers.
Reports to write from those (never hand-edited numbers):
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
- ML tier (`mlbench` mode): bench CSV rows preserved in evidence
  (`mlbench.rows`: records/s verbatim + derived MB/s, corpus
  sha256, source hashes); headline rate is the bench's own
  in-process timing, wrapper wall is metadata only.

## 9. Babysitting with an on-rental opencode instance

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
4. **Checkpoint rule:** commit + push each phase’s results
   (`runs.jsonl`, `summary.json`, `env.json`, preflight log) to
   the rental branch immediately after the phase — the rental
   disk is ephemeral, GitHub is the archive.
5. Sleep breaks: safe anywhere between cells (resume = same
   outdir + same seed; completed reps are skipped).
6. Hard rules: no THP flips mid-outdir; no concurrent sections;
   measurement stops at T+8 h regardless of remaining cells —
   unfinished cells are recorded as not-run, never rushed.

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
