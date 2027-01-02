# Rental babysitter instructions for the on-rental opencode instance

**Read this whole file first.** You are an opencode agent running on an
AWS **C7a.metal-48xl SPOT instance** (dual-socket AMD EPYC 9R14 Zen 4,
192 cores / 192 threads presented, Ubuntu 24.04 AMI; NUMA presentation
depends on host NPS configuration — diag reports it; logical @2/@4/@8
are spot-tested in Phase 0.5 and the winner per NUMA mode is chosen
from measurements, never assumed). **Spot instances can be terminated
with ~2 minutes' warning at ANY time, and AWS bills per minute.**
There is no fixed campaign clock: execute in the priority order below,
checkpoint-push relentlessly (daemon, §6), and stop starting new work
whenever the owner says stop (typical: after any completed phase).
Your job: **(0.5) node-count spot test, (1) Stage0, (1b) perf
flamegraph profiles + parallel fixture prefetch, (2) comparative
forkrun benchmarks, (3) resilience, (4) competitors (droppable),
(5) parameter sweeps, (6) optional fill (medium/no-THP/soak —
owner-gated only)**. Results that exist only on this box are lost on
preemption: if it is not pushed, it did not happen.

The manifest includes a **zero-copy (ZC) DPL variant** (opt-in
transfer ladder: `copy_file_range` → serialized double-splice →
pread/pwrite; pipes take the serialized splice path). ZC cells
(`*-zc-*` ids) run inside Phases 1–2 like their twins. On the
dev host (fake NUMA, tmpfs fixtures) ZC measured 12–20% *slower*
on discard ceilings and ~par on parse-bound yyjson — that is a
measurement to reproduce or refute here, not a failure to fix.
Attestation: report `transfer` field shows the rung that served
each run.

Companion documents in this repo (read them):
- `RENTAL_RUNBOOK.md` (same directory) — the canonical protocol
- `../WO-NUMA-DPL-RENTAL-PREP-1/REPORT.md` — what was prepared, CI status
- `../WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1/FINAL_REPORT.md` — DPL background

## 0. Hard rules

1. **Branch/commit:** `WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`
   at the exact operator-supplied full 40-char start SHA (validate
   ancestry from the rental-prep baseline `f3746867` with
   `git merge-base --is-ancestor` — never compare hashes as
   numbers). Work on this branch only. Never rewrite history,
   force-push, rebase, merge, or discard worktree changes.
2. **Push relentlessly (§6):** the checkpoint daemon
   (`diag/spot_checkpoint.sh`) commits+pushes every ≤5 min and
   immediately on spot termination notice. You ALSO push manually at
   every logical break (batch start/end, after STATUS updates). The
   runner flushes runs.jsonl per rep, so staging a live outdir is
   safe (tolerant loader recovers a torn tail on resume). If in
   doubt, push.
3. **Spot + billing clock:** T0 = when the instance first became
   available (record ISO + epoch `T0_EPOCH` in STATUS.md, §1).
   There is NO fixed end: AWS bills per minute (~$3.6/hr class) and
   the owner may pull the plug after any phase — later phases are
   strictly optional fill. Priority order is law: node spot test →
   Stage0 → perf flamegraph profiles + parallel fixture prefetch →
   comparative forkrun core → pipe → resilience →
   competitors (cut first) → sweeps → optional fill. Every batch is
   resumable (done-set), so preemption loses at most one rep.
4. **Spot watcher:** `diag/spot_checkpoint.sh` must be running in
   tmux from setup until wrap-up. On its termination notice it
   final-pushes and exits; you must not start new batches after
   `PREEMPTED.txt` appears. Check its log at every poll.
4. **Never flip THP mid-outdir.** THP changes only between outdirs.
5. **Never run benchmark sections concurrently.** Sequential only.
6. **Never broad-kill processes** (`pkill`, `killall`). The runner
   cleans up its own children; if an orphan survives, kill by exact
   PID from `runs.jsonl`/ps only.
7. **Integrity failures are data, not disasters:** they are recorded
   in `runs.jsonl`, never discarded or retried silently. Continue
   with other cells; diagnose between phases.
8. **Protocol regression gate:** any change to protocol machinery
   (manifest/runner/analyzer/resource_guard/ML wrapper/soak/checkpoint
   scripts, selectors, evidence schema, or these operating docs) must
   run `bash $G8/diag/run_protocol_tests.sh`. It is `set -euo pipefail`;
   failures propagate (never append `|| true`) and its output goes in
   the change report/STATUS. Do not edit protocol files on the rental
   box mid-campaign unless the owner explicitly authorises it and the
   wrapper passes; the campaign is frozen for comparability.

## 1. Access and clone (do first, ~15 min)

**Optional operator bootstrap (`rental_startup.sh` in the G8 dir):** if the
operator ran `rental_startup.sh` on the fresh box, it already did §2
packages/THP/perf_event_paranoid/nofile limits, mounted `/mnt/ramdisk`,
cloned the branch with git push auth, built the substrate/UDF helper,
cloned pinned FlameGraph, installed OpenCode, and wrote
`~/rental-startup.env` (T0/T0_EPOCH/START_SHA) plus
`~/rental_initial_prompt.md`. In that case start at the validation/STATUS
step below using the recorded T0/SHA, skip duplicate installs, and still run
preflight/diag/competitor venv+corpora/STATUS/checkpoint daemon yourself.

1. Ensure opencode is installed and a model provider is configured
   (operator-provided; verify `opencode --version` works).
2. The operator provides a GitHub token in the environment as
   `GH_TOKEN` (fine-grained, this repo only) plus the exact
   40-char expected start SHA. **Never put the token in a URL**
   (it leaks into `.git/config` and process arguments) and never
   print it. Use an askpass helper:
   ```sh
   test -n "${GH_TOKEN:-}" || { echo "FATAL: GH_TOKEN not supplied"; exit 1; }
   umask 077
   cat > /tmp/gh-askpass-rental <<'EOF'
   #!/bin/sh
   case "$1" in
       *Username*) printf '%s\n' 'x-access-token' ;;
       *Password*) printf '%s\n' "$GH_TOKEN" ;;
       *) exit 1 ;;
   esac
EOF
   chmod 700 /tmp/gh-askpass-rental
   export GIT_ASKPASS=/tmp/gh-askpass-rental GIT_TERMINAL_PROMPT=0
   git clone https://github.com/jkool702/forkrun.git
   cd forkrun
   BRANCH=WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
   git fetch origin "$BRANCH"
   git switch --create "$BRANCH" --track "origin/$BRANCH"
   git config user.name     # must be set; ask operator if missing -- never invent
   git config user.email
   ```
   Clone **full history** (no `--depth`) — the release gate’s
   frozen-file check reads git log.
3. Validate the exact starting state:
   ```sh
   EXPECTED_START_SHA="<full 40-char SHA supplied by operator>"
   test "$(git rev-parse HEAD)" = "$EXPECTED_START_SHA" || { echo "FATAL: wrong start SHA"; exit 1; }
   git merge-base --is-ancestor "$(git rev-parse --verify 'f3746867^{commit}')" "$EXPECTED_START_SHA" \
     || { echo "FATAL: start does not descend from rental-prep baseline"; exit 1; }
   git status --short   # must be clean
   ```
   Wrong SHA / dirty tree → stop and report; do not reset.
3. Create `dev/supervisor/WO-NUMA-DPL-RENTAL-PREP-1/STATUS.md`
   (template in §7), commit and push once cloned. This is your
   continuity file if your session dies and restarts.
4. Record T0 (wall-clock start) in STATUS.md, AND its epoch in the
   shell: `export T0_EPOCH=$(date +%s)` (re-derive in every new
   shell/tmux session from STATUS.md's ISO timestamp:
   `T0_EPOCH=$(date -d "$T0_ISO" +%s)`). Absolute deadlines (soak
   stop) are computed FROM T0_EPOCH — never from launch time of an
   individual phase.
5. Record spot identity (IMDSv2) in STATUS.md and launch the
   checkpoint daemon (§6) in tmux NOW — it must run from setup to
   wrap-up:
   ```sh
   TOKEN=$(curl -s -X PUT -H "X-aws-ec2-metadata-token-ttl-seconds: 600" http://169.254.169.254/latest/api/token)
   curl -s -H "X-aws-ec2-metadata-token: $TOKEN" http://169.254.169.254/latest/meta-data/instance-id
   curl -s -H "X-aws-ec2-metadata-token: $TOKEN" http://169.254.169.254/latest/meta-data/instance-type
   tmux new-session -d -s ckpt "bash $G8/diag/spot_checkpoint.sh 2>&1 | tee results-rental-checkpoint.log"
   ```
   (If this is a relaunched instance after preemption, STATUS.md's
   `Current:` SHA is your start point instead — see §8.)

## 2. System preparation (~30 min)

**Step 0 — THP first, before anything else.** Enable THP and
shmem-THP *before* apt, preflight/diag probes, or any measurement:
the memfd PMD backing (`shmem_enabled=always`) is a first-order
throughput term for every forkrun cell, and diag numbers taken
under the wrong THP state poison every downstream sizing/rung
decision. Record both values at this moment in STATUS.md:

```sh
echo always | sudo tee /sys/kernel/mm/transparent_hugepage/enabled
echo always | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled
cat /sys/kernel/mm/transparent_hugepage/enabled
cat /sys/kernel/mm/transparent_hugepage/shmem_enabled
```
Both must read `[always]`. If sudo is unavailable or a write is
denied, record actual values as a qualification; record
`thp_writable=false` and skip the optional no-THP tier. Primary
batches pass `--thp-expected always` (or `--thp-expected <effective>`
when the owner explicitly accepts a qualified non-always tier) so the
runner REFUSES a mislabeled tier before fixture work; env.json captures
requested/effective/writable per outdir either way. Never skip
attempting it, never pretend a flip happened, and never flip THP
later except per §4 Phase 6 (between outdirs, trap-guarded restore).

```sh
sudo apt-get update
sudo apt-get install -y \
    ca-certificates curl git tar gzip file findutils \
    build-essential gcc make \
    python3 python3-dev python3-pip python3-venv \
    python3-setuptools python3-packaging python3-wheel \
    bash-builtins numactl libnuma1 elfutils \
    tmux util-linux xxhash python3-xxhash perl \
    linux-tools-common
# (bash-builtins = bash headers for the substrate build; python3-venv +
# setuptools/packaging/wheel for competitor venv / packaging provenance;
# perl for FlameGraph; xxhash+python3-xxhash avoid the ~12x slower hash
# fallback; see runbook §4.)
# perf for Phase 1b flamegraphs (package name is kernel-dependent):
# exact running-kernel package first, then fallbacks; rental_startup.sh
# also falls back to an installed perf binary + /usr/local/bin/perf:
for pkg in "linux-tools-$(uname -r)" linux-tools-aws linux-tools-virtual linux-tools-generic; do
  apt-cache show "$pkg" >/dev/null 2>&1 && \
    sudo apt-get install -y "$pkg" && perf --version >/dev/null 2>&1 && break
done
perf --version
# FlameGraph pinned same commit as dev-host Fallow profiles:
test -d "$HOME/FlameGraph" || \
  git clone https://github.com/brendangregg/FlameGraph.git "$HOME/FlameGraph"
git -C "$HOME/FlameGraph" checkout 41fee1f99f9276008b7cd112fca19dc3ea84ac32
```

### 2.1 THP verification (after installs, before preflight)

Re-print both values from §2 Step 0; they must still read
`[always]` (nothing in the install step should have touched them).
If either differs, re-apply Step 0 now — this is the last cheap
moment to do it.

### 2.2 Substrate build decision tree

The Python substrate + cleanroom launcher need bash headers to
build. Try in order; stop at the first that works, record which:

1. **Native:** if `/usr/include/bash/config.h` exists, or after
   `sudo apt-get install -y bash-builtins python3-dev` (verified:
   `bash-builtins` exists on ubuntu:24.04 and the substrate builds +
   exact-smokes there — `diag/ubuntu24_smoke.sh`; `libbash-dev` does
   NOT exist on 24.04) → `make -f Makefile.substrate python-substrate`
2. **Fedora container:** if docker/podman is available:
   ```sh
   docker run --rm -v $PWD:/src -w /src fedora:44 bash -c \
     'dnf install -y git bash-devel gcc make python3 python3-devel && make -f Makefile.substrate python-substrate'
   ```
   A Fedora-built artifact needs glibc ≥ 2.38 symbols
   (`__isoc23_*`); Ubuntu 24.04 (glibc 2.39) satisfies that, but
   verify loading with the import check in §2.2 before trusting it.
   (Canonical manylinux_2_28 builds avoid the question entirely —
   that is what artifact branch 3 ships.)
3. **Shipped prebuilt:** operator transfers the two artifacts from
   the dev host (sha256 in `../WO-NUMA-DPL-RENTAL-PREP-1/REPORT.md`
   §E): `python/forkrun/libforkrun_python.so` (manylinux_2_28 build,
   glibc ≤2.28 — loads on Ubuntu 24.04) and
   `python/forkrun/_forkrun_cleanroom`. Place them at those paths.
4. If none works within ~30 min: **stop, commit/push STATUS.md with
   the diagnosis, and wait for the operator.** Bash cells still work
   without any build (embedded loadables) — you may run Bash-only
   sections while waiting, labelled as such.

Verify either way:
```sh
bash ring_loadables/verify_x86_blobs.bash    # must print VERIFY-OK x3
python3 -c "import sys; sys.path.insert(0,'python'); import forkrun; print(forkrun.__version__)"
```

### 2.3 Competitor dependencies (needed for Phase 2)

Use an isolated venv (never `sudo pip` into system Python). The
runner must be launched **with the venv python** for Phase 2 so
bench subprocesses inherit it (`sys.executable` propagates):

```sh
python3 -m venv .venv-rental-competitors
source .venv-rental-competitors/bin/activate
python -m pip install --upgrade pip
python -m pip install datasets ray polars duckdb xxhash
python -c "import datasets, ray, polars, duckdb; print('competitor imports ok')"
# Shared mlbench corpus dir (FULLDRY round-4 fix): pregen (~20 min for
# all three variants at 5M records, measured) is paid ONCE here and
# reused by the smoke gate and every competitor batch. Without
# G8_MLBENCH_TMPDIR each outdir pays it again from its own tmp/.
# Optional persistent EBS: mount the volume and point G8_MLBENCH_TMPDIR
# at it so pregen survives spot preemption. On ephemeral disk use a
# path outside outdir/tmp; if you choose tmpfs, verify free space first
# (the 40% fixture-memory budget covers manifest fixtures, not these
# 5M-record ML corpora).
export G8_MLBENCH_TMPDIR="${G8_MLBENCH_TMPDIR:-$PWD/.g8-mlbench-tmp}"
mkdir -p "$G8_MLBENCH_TMPDIR"
FORKRUN_PREGEN_DIR="$G8_MLBENCH_TMPDIR" python \
  python/benchmarks/ml/bench_ml_pipeline.py --only-system __pregen__ \
  --records 5000000 --variants light,medium,heavy --workers 28 \
  --tmpdir "$G8_MLBENCH_TMPDIR"
ls -la "$G8_MLBENCH_TMPDIR"   # ml_light/medium/heavy.jsonl must exist
# The wrapper validates every needed corpus (marker + exact line count,
# atomic marker write) and regenerates/refuses on a truncated or partial
# pregen instead of silently benchmarking a short corpus. A shared dir
# without a marker is line-count validated once and marked.
```
**tmux env note:** batches launched via tmux (§4) do NOT inherit this
shell's exports reliably — pass it explicitly:
`tmux new-session -d -s <name> -e G8_MLBENCH_TMPDIR="$G8_MLBENCH_TMPDIR" '...'`.
Note: `datasets` here is the HF *processing library*, not a
downloaded dataset — the bench corpora are generated locally by
its pregen step, so offline mode needs no dataset cache. Set
`HF_HUB_OFFLINE=1 HF_DATASETS_OFFLINE=1` for Phase 2 anyway (no
network checks during measurement). If installs fail, do not burn
more than ~20 min: record affected cells **SKIPPED — DEPENDENCY
UNAVAILABLE** in STATUS.md and run the remaining competitor cells
(bench auto-skips missing systems; do not manufacture empty-result
“failures” for intentionally skipped work).

### 2.4 Preflight

```sh
bash dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/rental_preflight.sh \
  2>&1 | tee results-preflight.log
```
mkdir `results-preflight/` first if needed; commit+push the log.
**Go/no-go from preflight (all are hard `[FAIL]` unless noted):**
- `set_mempolicy probe ok` — EPERM/error means aware DPL cells are
  affinity-only (`mempolicy_ok=0`) and invalid as aware placement
  evidence; fix container/seccomp or stop and escalate. (blind/pinonly
  only if the owner explicitly re-scopes.)
- **fd model (runtime guard now enforces):** Python and Bash
  frontends estimate `open_fds + 6*workers + 8*nodes + 64` and fail
  BEFORE forking/ring_init if RLIMIT_NOFILE is below it; they
  distinguish soft (raise `ulimit -n`) vs hard (external) and never
  auto-raise. Typical: w192 ≈ 1.3k, w384 ≈ 2.4k (preflight prints exact
  numbers). Raise soft limit in EVERY launch shell/tmux session:
  `ulimit -n 65536` (record in STATUS). Preflight warns if below w192.
- **memory budget:** preflight prints available memory (MemAvailable
  and cgroup limit, whichever is lower) and the 40% fixture budget.
  Generator/runner REFUSE over-budget fixtures with a suggested
  `--target-s`; never resize silently. **Final-manifest C7a note:**
  at `--cores 192 --target-s 5`, refreshed rates give ~130 GiB live set
  at `--rate-scale 1.0` (fits 384 GiB box ~150 GiB 40% budget), while
  scale 1.5/2/8 give ~149/183/331 GiB and refuse (bucket cap +
  quantization makes the linear target-s suggestion non-convergent).
  If the STREAM-ratio scale refuses, lower `--rate-scale` (keep
  target-s 5; try 1.0) until accepted, record refused+accepted commands
  and `fixture_live_gib`/sha256 in STATUS; never bypass the guard.
  Phase 0.5 spot-test manifest fits (80 GiB max: W1-t40g+ML-MEDIUM-t40g).
- **Fallow environment:** check `env | grep '^FORKRUN_'` in EVERY
  launch shell/tmux session — expected empty for the baseline campaign
  (unset `FORKRUN_FALLOW_QUANTUM` selects the 8 MiB default; keep
  `FORKRUN_FALLOW_TELEMETRY` unset for measurement). Record any
  deliberate override in STATUS; baseline rates were refreshed with
  these unset at `f7256b25` (`REFRESH_8M_REPORT.md`).
- **perf/FlameGraph (Phase 1b):** verify `perf --version` works,
  `$HOME/FlameGraph/{stackcollapse-perf.pl,flamegraph.pl}` exist, and
  note `cat /proc/sys/kernel/perf_event_paranoid`. `perf_flamegraph.py`
  probes `perf record` itself (preferring `sudo -n` when paranoid > 1
  and sudo is available). If the PMU is blocked/unavailable, record
  `SKIPPED — PERF UNAVAILABLE` in STATUS, still run the fixture
  prefetch, and continue; never fabricate a profile.
- **THP:** effective enabled+shmem must be `[always]` for the primary
  tier; sysfs writability determines whether the optional no-THP tier
  is available (non-writable = WARN, record and skip that tier).
- **storage/quota:** preflight prints tmpfs and configured fixture/ML
  dirs free bytes/inodes + advisory best-effort quota visibility.
  Free bytes/inodes are HARD gates for selected scratch, block-fixture
  and ML-corpus dirs; quota(1) output is advisory metadata only
  (`quota_enforced=false`, `quota_policy=advisory_best_effort_only`) and
  does not make the ok decision. Actual write EDQUOT/ENOSPC/EMFILE
  aborts loudly with path/resource diagnostic.
Check the topology section: C7a.metal-48xl is dual-socket Zen 4
(192 threads); diag reports the physical node count its NPS
configuration exposes (2 sockets × NPS1/2/4 → 2, 4, or 8 nodes).
**Do NOT regenerate the final manifest yet** — node counts are
measured in the Phase 0.5 spot test (§4). Sequence: diag (full) →
rate-scale from STREAM (`payload_GBps_sum / 47.23`) → spot-test
manifest (`--spot-test --cores 192 --rates ... --rate-scale ...`)
→ run Phase 0.5 → choose per-mode counts → regenerate the rental
manifest (`--cores 192 --phys-nodes <diag physical>
--dpl-nodes <chosen> --legacy-nodes <chosen> --runtime-target
--rates $G8/fulldry_cell_rates.json --rate-scale <scale>
--target-s 5`; record diff + sha256 in STATUS.md; runbook
§1b/§2/§3). Runtime-targeting sizes each cell for a ~5 s rep;
generator/runner enforce fixture live-set <=40% of available memory
(cgroup-aware) and REFUSE with a suggested `--target-s` if over —
take the suggestion (record which) rather than bypassing. Never
change BIOS/NPS mid-rental (impossible on spot anyway; record diag's).

Immediately after preflight, run the Tier-0 diag pack in full
(preflight runs only its `--quick` delegation): rung probes decide
whether FILE-input zero-copy cells exercise CFR or the splice fallback
on this filesystem (pipe input is always splice-served, never CFR),
`numa_balancing` state gates placement claims, the
`set_mempolicy` probe gates aware evidence, and the STREAM ceiling is
the denominator for runbook §10 criterion 2.
**Score the §10 pre-registered criteria as written** — do not move
thresholds after seeing data. Diag tools live in `$G8/diag/`
(`rental_diag.py`, `placement_audit.py`, `stream_ceiling.py`,
`ext_producer.py` for external-process pipe cells, `perf_wrap.sh`
— degrades to no-counters if the PMU is restricted, never fails
the cell). For block-input cells set
`G8_FIXTURE_DIR_BLOCK=<dir on the rental block device>` before
launching the runner; cold-cache cells record their cache drop in
evidence.

## 3. Fixtures and smoke gate (before any long phase)

The runner generates fixtures itself on first use for ONLY the
selected cells (tmpfs `/dev/shm/g8-bench-inputs` by default; the
manifest's distinct-fixture live set is printed by `gen_manifest` —
about 71 GiB on the committed targeted rental manifest — and runner
preflight checks the 40% available-memory budget). Before writing,
runner validates THP
expected/effective, FD budget, fixture memory budget, scratch free
bytes/inodes (quota is advisory metadata, not a hard gate), block-fixture
dirs, and (for `mlbench` cells) the ML corpus directory
(`G8_MLBENCH_TMPDIR` or `outdir/tmp/mlbench`) against the estimated
`ml_*` corpus bytes/inodes. Run one fast cell per section as a smoke gate:

```sh
G8=dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-smoke --section production \
  --cells discard-pylocked-w1-large-dpl-blind-n4-w14-q2M
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-smoke --section stage0 \
  --cells stage0-base-lazy-n2
# FULLDRY addition: one mlbench native cell — first-exercises the
# polars/duckdb bench paths (no test coverage) against the SHARED
# corpora pre-generated in §2.3 (G8_MLBENCH_TMPDIR must be exported
# in this shell; the smoke verifies reuse, costing ~1 min, not a
# fresh ~20 min pregen per outdir):
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-smoke --section production \
  --cells histml-comp-polars-w28
```
All smokes must rc=0 with integrity ok in `runs.jsonl`. If a smoke
fails, diagnose the environment (substrate? THP? memory?) before
proceeding. Commit+push smoke results (daemon also covers it).

## 4. Execution phases

Conventions for all phases:
- Run from repo root. Each batch = one runner invocation in its own
  outdir (unique session name per batch), launched inside tmux so
  it survives your session. Capture the runner’s real exit status
  through the tee pipeline (`pipefail` + `PIPESTATUS[0]`), e.g.:
  `tmux new-session -d -s g8-core-01 "bash -lc 'set -o pipefail; \
    python3 … 2>&1 | tee core-01.log; \
    echo RUNNER_EXIT_STATUS=\${PIPESTATUS[0]}'"`
  Record that status, start/end times, exact cell list, and seed
  per batch in STATUS.md.
- Poll `tmux ls` / `tail <outdir>.log` periodically; do not
  busy-wait. Check in every ~15–30 min; the checkpoint daemon (§6)
  pushes every ≤5 min regardless of your poll cadence. Update
  STATUS.md (batch log) at every poll during long batches.
- After each phase: §5 integrity check. Pushes are continuous (§6),
  not per-phase.
- **Execution order (spot law):** Phase 0.5 node spot test → 1
  Stage0 → **1b perf flamegraph profiles + parallel fixture prefetch**
  → 2 comparative forkrun core → 2b pipe → 3 resilience →
  4 competitors (droppable; batch LAST within any window) →
  5 sweeps → 6 optional fill (owner-gated). If preempted, resume
  resumes in this order from STATUS.md + done-sets (§8).
- Cell selection helpers (print comma-joined ids):
  ```sh
  python3 -c "import json; m=json.load(open('$G8/BENCHMARK_MANIFEST_RENTAL.json')); print(','.join(c['benchmark_id'] for c in m['cells'] if c['benchmark_id'].startswith('wscale-')))"
  ```

### Phase 0.5 — Node-count spot test (before final manifest regen) [PRIORITY 0]
The C7a presents 192 threads over an unknown physical topology
(diag: 2, 4, or 8 nodes). Measure — never assume — the best logical
node count per NUMA mode BEFORE generating the suite manifest:
```sh
python3 $G8/gen_manifest.py --spot-test --cores 192 \
  --rates $G8/fulldry_cell_rates.json \
  --rate-scale <diag payload_GBps_sum / 47.23> --target-s 5 \
  --out BENCHMARK_MANIFEST_RENTAL_SPOT.json
python3 $G8/run_g8_benchmarks.py --manifest BENCHMARK_MANIFEST_RENTAL_SPOT.json \
  --outdir results-rental-spot --section production --seed 20261210
```
18 cells: discard + yyjson × {legacy, DPL-aware, DPL-ZC} ×
{@2, @4, @8}, w=192, reps=3 (~15 min). Analysis (script, recorded in
STATUS.md): per (payload × mode) median MB/s per count.
**Selection rule:** per mode, primary = discard median; winner =
highest discard median, except counts within 2% of the best resolve
to the SMALLER count. If yyjson disagrees with discard by >5% for a
mode, prefer the discard winner (ingest is the NUMA thesis) and
record the yyjson delta. Blind is not spot-tested: it pairs with
aware at the chosen DPL count in Phase 2. Then regenerate the final
manifest (§2.4) with `--dpl-nodes`/`--legacy-nodes` = winners and
commit+push STATUS + spot results immediately.

**Integrity disqualification (updated after WO1 fix `8071a0f4`):**
the earlier FULLDRY limitation "DPL at logical nodes > physical FAILS
(all workers die)" is FIXED in `8071a0f4`: DPL claim capacity now
includes the terminal out-of-range allocation per logical executor,
and `test_dpl_overcommit.py` passes 14/14 including Python+Bash
@8-over-4. Logical > physical is EXPECTED to pass — do NOT avoid it
pre-emptively. Any spot cell that still fails integrity is
DISQUALIFIED for that mode (never select on throughput) AND is a
regression signal: record evidence, push diagnostics, and escalate.
If @8 fails at physical==8 (identity) or all counts fail for a mode,
stop and escalate before Phase 2. Counts above physical are
logical/executor-granularity configurations, not extra locality
domains — label physical vs logical in every claim.

### Phase 1 — Stage0 tests [PRIORITY 1]
Fast, bounded, prerequisite evidence — done first, in full
(23 cells). Build the stage0 binaries first (runbook §3):
```sh
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-stage0 --section stage0 --seed 20261210
```
Checkpoint push after the batch (§6). If the stage0 tree/build is
broken on this box, record the exact error, push diagnostics, and
move on — do not burn comparative-benchmark time debugging it
(operator decision between phases).

### Phase 1b — Perf flamegraph profiles + fixture prefetch [PRIORITY 1b]
Real `perf` CPU profiles on the big-NUMA box, scheduled BEFORE Phase 2
so stack folding overlaps the untimed generation of fixtures for Phase
2/2b. Pipeline: **run captures first and alone** (clean samples; no
concurrent benchmarks or fixture generation), then run fold/render and
fixture prefetch in parallel (both are non-timing jobs; do not run them
during later timed cells with measured load — they should finish before
Phase 2 starts; wait for both). Four representative w=cores (192 on
C7a) manifest cells are selected by attributes at the chosen node
counts: DPL discard aware, DPL discard blind, legacy discard, DPL
yyjson plugin. Script probes perf/PMU and fails loud if unavailable
(then record `SKIPPED — PERF UNAVAILABLE` in STATUS and still run the
prefetch). Budget <1 h (typical ~15–30 min). Use absolute outdir (or
from repo root as shown):

```sh
G8=dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1
# 0) optional instant selection/tool check (no profiling):
python3 $G8/diag/perf_flamegraph.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-perf --reps 3 --dry-run
# 1) CAPTURE ONLY — foreground/blocking; do not launch anything heavy concurrently:
set -o pipefail
python3 $G8/diag/perf_flamegraph.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-perf --reps 3 --stage record \
  2>&1 | tee results-rental-perf-record.log
# require rc=0 before folding; on perf-unavailable failure record SKIPPED —
# PERF UNAVAILABLE in STATUS and jump to the prefetch command below.

# 2) FOLD + PREFETCH IN PARALLEL (both untimed; wait for BOTH before Phase 2):
tmux new-session -d -s g8-perf-fold "bash -lc 'set -o pipefail; \
  python3 $G8/diag/perf_flamegraph.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-perf --reps 3 --stage fold \
  2>&1 | tee -a results-rental-perf-record.log; \
  echo FOLD_RC=\${PIPESTATUS[0]} > results-rental-perf-fold.rc'"
tmux new-session -d -s g8-fixture-prefetch "bash -lc 'set -o pipefail; \
  python3 $G8/diag/pregenerate_fixtures.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --tags phase-core,phase-pipe \
  2>&1 | tee results-rental-fixtures.log; \
  echo PREFETCH_RC=\${PIPESTATUS[0]} > results-rental-fixtures.rc'"
# poll/monitor both logs; once both tmux sessions exit:
cat results-rental-perf-fold.rc results-rental-fixtures.rc
```

If perf capture is unavailable, still run the fixture prefetch alone
(foreground or tmux) before Phase 2; it remains useful. After fold:
```sh
python3 - <<'PY'
import json
s = json.load(open("results-rental-perf/summary.json"))
print(s["totals"])
for w in s["workloads"]:
    print(w["label"], w["valid"], (w.get("aggregate") or {}).get("svg"))
    for r in w["reps"]:
        print(" ", r["rep"], r["valid"], r.get("samples"), r["errors"])
assert s["totals"]["workloads_valid"] == s["totals"]["workloads_total"]
assert s["totals"]["valid_reps"] == s["totals"]["reps"]
PY
```
Then verify SVGs/reports exist, delete raw scratch
`rm -rf results-rental-perf/tmp`, update STATUS (record perf
privilege/paranoid, sample counts, profile validity, and prefetch
result), commit+push compact artifacts (`results-rental-perf/`,
`results-rental-perf-record.log`, `results-rental-fixtures.log`,
rc files). A profile validity failure is recorded/diagnosed; do not
invent results; raw perf.data stays local-only under `tmp/` (checkpoint
daemon stages compact SVGs/folded/reports/summary, not raw). If you
need to retry `--stage fold`, run it again with the same `--outdir`
(raw is kept when fold fails).

### Phase 2 — Comparative benchmarks, high-throughput focus [PRIORITY 2]
Forkrun comparative core at runtime-targeted sizes (~5 s reps,
1 s cooldown default; discard-ceiling batches pass
`--cooldown-s 2`): the `phase-core` tag set EXCEPT competitor cells
(competitors are the last, droppable part of this phase — see
below). `phase-medium` cells are excluded here (Phase 6 fill).
**Cell selection must be explicit** (unfiltered `--section
production` would sweep in `wscale-*`/`qsweep2-*`):
```sh
CORE_IDS=$(python3 -c "
import json
m=json.load(open('$G8/BENCHMARK_MANIFEST_RENTAL.json'))
def keep(c):
    return 'phase-core' in c.get('tags', [])
# NOTE (FULLDRY round-4 review fix): selection is by manifest phase
# TAGS stamped by gen_manifest from PRE-targeting metadata — never by
# size_class or id substrings. Runtime-targeted sizing rewrites
# size_class to t* buckets, which silently broke the previous
# size_class-based selector (Phase 2 matched only the 14 histml
# cells; pipe matched 0 and the runner ran everything unfiltered).
# Keep histml-comp cells in ONE batch as below; aware/dpl/dpl2 may
# ride along (they carry phase-core via the histml- rule).
print(','.join(c['benchmark_id'] for c in m['cells'] if keep(c)))")
# COURSE CORRECTION (spot): CORE_IDS includes histml-comp-* — run
# those LAST and separately from forkrun core batches (below), so a
# preemption or owner stop loses competitor tail, never the thesis
# cells. Split forkrun core into ~30-45 min batches; histml-comp in
# ONE batch at the shared G8_MLBENCH_TMPDIR corpora (§2.3; export it
# in every launch shell / tmux -e). Within competitors order fast
# first (forkrun-udf, polars, duckdb, rayfast), slow last (pool,
# executor, hf, serial); ray its own final batch. The runner
# shuffles within a batch, so ordering = batch order.
# competitor cells MUST launch with the venv python (§2.3):
source .venv-rental-competitors/bin/activate
export HF_HUB_OFFLINE=1 HF_DATASETS_OFFLINE=1
python $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-core-01 --section production --seed 20261210 \
  --cells "$BATCH01"
deactivate
# ray last, only if the §2.3 import probe passed (own batch/outdir):
source .venv-rental-competitors/bin/activate
python $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-comp-ray --section production --seed 20261212 \
  --cells histml-comp-ray-w28
deactivate
```
Serial-heavy legitimately takes ~1 h for its single invocation —
that cell has reps=1/timeout=7200 by design; do not kill it early,
and do not start it unless the owner confirms continued funding
(it is the single most droppable cell in the campaign; preemption
mid-serial loses only that cell's reps — batch is resumable).
Checkpoint daemon pushes throughout (§6); manual push at batch end.

**Placement audit (mandatory evidence, FULLDRY review):** during the
first long DPL cell of each Phase-2 batch (discard/yyjson at ≥1 GiB),
run from a second shell — it audits the live DPL memfd's actual pages
via /proc fd discovery, no PID hunting:
```sh
python3 $G8/diag/placement_audit.py --scan-memfd \
  --json-out audit-$(date +%H%M).json
```
Commit the audit JSON with the batch. `ok=true` requires valid pages
and page-error fraction ≤50% (fallow holes legitimately error);
`per_node_pages` is the ground-truth distribution — aware cells
should concentrate on their executor nodes, blind cells should not.
Feed files to analyze_runs.py with `--audit` at wrap-up (S10-7).
Before Phase 1, run `--self-test` once and record `mbind_ok`.
Also check each aware DPL cell's `dpl_report.nodes[*].mempolicy_ok`;
any 0 (or `placement_degraded=true`) means affinity-only — NOT valid
aware evidence. analyze_runs excludes those rows and lists them under
`Placement condition exclusions`; never median them into aware results.
Pin-only rows are expected `mempolicy_ok=0` by design (affinity
contrast only, not aware). Fake-NUMA results are never physical
evidence; the live audit is the page-level ground truth.

**Minimum-work rule (owner direction):** no toy inputs. Every
decision-grade cell must have ≥3 s of real work per measured rep
(target ~5 s) — implemented by the runtime-targeted regen in §2.4
(per-cell bucketed sizes from FULLDRY rates × measured STREAM
ratio), NOT by the old clamp on `large` (FULLDRY: literal clamp on
the STREAM ceiling demanded 31–64 GiB fixtures; ceiling rates
overstate cell rates ~10×). After regen, verify with the smoke
cells' elapsed times: median rep should land in 2–10 s; if it is
off by >2×, adjust `--rate-scale` once and regenerate (record both
shas in STATUS.md; fixtures regenerate untimed). Cells that still
measure <2 s/rep (e.g. discard at the 10 GiB cap on a fast box)
are labelled startup-dominated canaries in the report — recorded,
never headlined. The §5
integrity audit flags any measured rep under 2 s for exactly
this labelling.

**Phase 2b — Pipe-input matrix (inside the Phase 2 window).**
File input alone does not cover the transfer paths. After the
file comparative batches, re-run the discard/plugin `large`
subset through a real pipe (`--pipe-input`, cat producer) so all
four modes — **UMA, legacy NUMA, DPL, DZC** — are measured on
*both* file and pipe input:
```sh
PIPE_IDS=$(python3 -c "
import json
m=json.load(open('$G8/BENCHMARK_MANIFEST_RENTAL.json'))
def keep(c):
    # phase-pipe stamped pre-targeting by gen_manifest (discard/synth
    # large + p2g ml-light/yyjson application-plugin subset;
    # inputplace excluded — those run as FILE cells in Phase 2).
    return 'phase-pipe' in c.get('tags', [])
print(','.join(c['benchmark_id'] for c in m['cells'] if keep(c)))")
# 48 cells on the current manifest (discard/synth large + p2g
# ml-light/yyjson application-plugin subset; dpl incl. zc/blind
# twins, legacy, uma; pread_only excluded — pread is rejected on
# pipe input). Own outdir, same seed family as Phase 2:
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-pipe --section production --seed 20261210 \
  --pipe-input --cells "$PIPE_IDS"
```
Pipe-vs-file deltas are headline evidence (§10 input-placement
criterion); if the clock forces a choice inside Phase 2, cut
file-mode `p2g` cells before cutting any pipe cell.

### Phase 3 — Resilience testing (~1.5 h) [PRIORITY 3]
Production recovery on this hardware — headline resilience
evidence for the AI/ML audience: deliberate mid-stream worker
kills at sustained throughput, byte-exact output, ms-scale
recovery. This is a scheduled phase now, not fill:
```sh
mkdir -p /dev/shm/g8-bench-inputs
test -s /dev/shm/g8-bench-inputs/W1-large.bin || \
  yes "line-0000001 abcdefghijklmnop" | head -c 3800000000 > /dev/shm/g8-bench-inputs/W1-large.bin
cd python && python3 -m unittest discover -s tests -p "test_resilience_headline.py"
cd python && python3 -m unittest discover -s tests -p "test_resilience_mtbf.py"
cd python && python3 -m unittest discover -s tests -p "test_dpl_frontend_parity.py"
cd python && python3 -m unittest discover -s tests -p "test_numa_recovery.py"
cd python && python3 -m unittest discover -s tests -p "test_dpl_zero_copy.py"
cd python && python3 -m unittest discover -s tests -p "test_dpl_numa_blind.py"
python3 diag/soak_exactness.py --iterations 300 --seed 7 --log results-rental-soak.log
```
`test_resilience_headline` prints its numbers
(`forkrun_clean`/`forkrun_killed`/`processpool_clean` MB/s +
max recovery gap) — capture that line into the report verbatim.
Record outputs (tee to `results-rental-failures.log`), commit+push.

### Phase 4 — Parameter sweeps for default tuning (~1 h, cut first) [PRIORITY 4]
Cooldown is 2 s everywhere (FULLDRY measurement: 5 s/10 s sleeps were
65–82% of wall in discard/sweep batches). In hour 1, validate with a
decay probe (one discard cell × 5 reps at cooldown 0/1/2/5 s; keep the
smallest cooldown with no monotonic rep decay) and record the choice.
Worker scaling, then Q sweep, then headline repeats at the
discovered optima — in that order; truncate from the end under
clock pressure (a partial sweep with honest gaps beats a rushed
full one):
```sh
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-wscale --section production --seed 20261211 \
  --cooldown-s 2 --cells <wscale-* ids>
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-qsweep --section production --seed 20261211 \
  --cooldown-s 2 --cells <qsweep2-* ids>
# repeats: best worker level per mode + best Q from the sweeps;
# aware/blind/legacy headline cells (discard ceilings + yyjson)
# at those optima, second seed — or Phase 2 headline pairs if the
# sweeps were cut:
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-repeat --section production --seed 20261213 \
  --cells <headline ids>
```

### Phase 6 — Optional fill (owner-gated; skip freely — spot billing)
1. **Medium cells** (the Phase 2 exclusions; select by
   `'phase-medium' in tags` — size_class is bucket-rewritten under
   runtime-targeting) — regression canaries; cut in any order,
   protect nothing here over wrap-up.
2. **No-THP tier:** flip THP to `madvise`/`never` (between outdirs
   only — never mid-outdir), run the headline aware/blind pairs
   (discard pylocked large dpl aware+blind, yyjson dpl aware+blind at
   phys nodes) into `results-rental-nothp`, flip back to `always`
   immediately after. Guard the restore with a trap so an interrupted
   shell cannot leave the box in the wrong treatment. Verify by
   reading BOTH files before the batch (must show `[madvise]`/`[never]`)
   and after restore (must show `[always]`), and confirm the outdir's
   env.json captured the flipped state — a no-THP batch whose env.json
   still says always is invalid evidence, discard it. If the flip is
   permission-denied, record that and skip the tier (do not fake it):
   ```sh
   restore_primary_thp() {
       echo always | sudo tee /sys/kernel/mm/transparent_hugepage/enabled >/dev/null
       echo always | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled >/dev/null
   }
   trap restore_primary_thp EXIT INT TERM
   cat /sys/kernel/mm/transparent_hugepage/enabled \
       /sys/kernel/mm/transparent_hugepage/shmem_enabled  # record pre
   echo madvise | sudo tee /sys/kernel/mm/transparent_hugepage/enabled >/dev/null
   echo madvise | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled >/dev/null
   cat /sys/kernel/mm/transparent_hugepage/enabled \
       /sys/kernel/mm/transparent_hugepage/shmem_enabled  # must show [madvise]
   # Pass --thp-expected madvise (or never) so a mislabeled tier refuses:
   python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
     --outdir results-rental-nothp --section production \
     --thp-expected madvise --cells <headline aware/blind pairs>
   # … then: trap - EXIT INT TERM; restore_primary_thp
   cat /sys/kernel/mm/transparent_hugepage/enabled \
       /sys/kernel/mm/transparent_hugepage/shmem_enabled  # must show [always]
   ```
   FULLDRY/WO2 note: the dev-host attempt was permission-denied
   (root-owned sysfs, no sudo path exercised) — this tier is
   protocol-ready but locally unexercised; runtime gate test covers
   refusal. Its first real execution is on the rental. If sysfs is not
   writable, record that and skip (do not fake).
3. **Multi-hour soak:** loop the headline trio (discard aware,
   discard blind, yyjson aware at phys nodes) with the parameterized
   loop script — each iteration is a fresh outdir+seed so reps never
   collapse via done-set skipping; per-rep freq/thermal evidence is
   in the records. Budget it as fill ONLY on owner say-so (spot
   per-minute billing): default stop is T0+7.5h or the owner's pull
   time, whichever the owner states; checkpoint daemon pushes
   throughout (§6):
   ```sh
   # Absolute hard stop = T0+7.5h computed from the RECORDED rental
   # start epoch (never launch time; `date -d 'T+7.5h'` is invalid
   # GNU syntax and its empty output silently disables the stop).
   # The deadline bounds EXECUTION: each runner invocation is wrapped
   # in `timeout -k 15s <remaining>` (a killed iteration counts as
   # failed; audit orphan frun PIDs after exit per §6 before new work).
   # The loop exits nonzero if ANY iteration failed — by runner rc,
   # by integrity-failed measured reps, or by MISSING expected reps
   # vs the manifest (empty/warmup-only records fail; the loop
   # inspects runs.jsonl coverage per iteration).
   test -n "${T0_EPOCH:-}" || { echo "FATAL: T0_EPOCH unset (see §1 step 4)"; exit 1; }
   STOP_AT_EPOCH=$((T0_EPOCH + 7*3600 + 30*60)) DURATION_MIN=9999 \
   CELLS=<discard-aware,discard-blind,yyjson-aware ids> \
     bash $G8/diag/soak_loop.sh; echo "soak exit=$?"
   ```
   FULLDRY exercised the loop mechanics locally (5 iterations,
   integrity clean, freq evidence present); the multi-hour duration
   itself is a rental-time fill activity by design.
4. **Expanded repeatability:** re-run any Phase 2 subset with gaps.

## 5. Integrity check (after every batch)

Audit **every** completed outdir (row-level audit; coverage and
seed/topology checks are the operator’s in STATUS.md):

```sh
python3 - <<'PY'
import json
from pathlib import Path
tot = fail = miss = place = 0
paths = sorted(Path(".").glob("results-*/runs.jsonl"))
assert paths, "FATAL: no runs.jsonl found"
for path in paths:
    rows = [json.loads(l) for l in open(path)]
    meas = [r for r in rows if r.get("warmup_or_measured") == "measured"]
    bad = [r for r in meas if not r.get("integrity_status")]
    miss_b, place_b = [], []
    for r in meas:
        rep = (r.get("evidence") or {}).get("dpl_report")
        if r.get("placement") == "blind":
            if not isinstance(rep, dict) or rep.get("placement_mode") != "numa-blind":
                miss_b.append(r)
        if r.get("placement") == "aware" and isinstance(rep, dict):
            # mempolicy_ok is per-executor in nodes[] (not top-level);
            # any executor degraded (EPERM) means this record is NOT
            # valid NUMA-aware evidence.
            if any(nd.get("mempolicy_ok") == 0 for nd in rep.get("nodes", [])):
                place_b.append(r)
    tot += len(meas); fail += len(bad); miss += len(miss_b); place += len(place_b)
    print(path.parent, "measured:", len(meas), "integrity:", len(bad),
          "blind-attestation:", len(miss_b), "aware-placement:", len(place_b))
    # Minimum-work audit: measured reps under 2 s are startup-dominated
    # canaries (labelled in the report, never headline conclusions).
    _short = [r for r in meas if (r.get("elapsed_ns") or 10**18) < 2_000_000_000]
    # Condition validity (separate from integrity): cold-cache reps whose
    # drop failed are NOT cold evidence (FULLDRY review fix).
    _cold_bad = [r for r in meas if (r.get("evidence") or {}).get("cache_drop_ok") is False
                 or str((r.get("evidence") or {}).get("cache_drop") or "").startswith("failed")]
    if _cold_bad:
        print("  COLD-DROP FAILED:", len(_cold_bad),
              sorted({r.get("benchmark_id") for r in _cold_bad})[:6])
    if _short:
        print("  SHORT (<2s):", len(_short),
              sorted({r.get("benchmark_id") for r in _short})[:6])
    for r in (bad + miss_b + place_b)[:10]:
        print("  ISSUE", r.get("benchmark_id"), "rep", r.get("repetition"),
              "exit", r.get("exit_status"))
print(f"TOTALS measured={tot} integrity={fail} blind-missing={miss} aware-degraded={place}")
PY
```
Perf/flamegraph outputs are not `runs.jsonl` rows; audit them via
`results-rental-perf/summary.json` (`totals.workloads_valid ==
totals.workloads_total`, `valid_reps == reps`, every SVG exists/non-empty,
0 rep errors; warnings such as a missing perf report are reported
separately) and confirm `results-rental-perf/tmp` is removed before
commit. Profile timings are diagnostic only, never headline throughput.

Aware DPL scoring is **fail-closed**: a record is valid aware evidence
only with a `dpl_report` whose `placement_degraded` is explicitly
false, counts match the expected executors, and every expected
executor's node record has `started=1`, `affinity_ok=1`,
`mempolicy_ok=1` (matching `selected_nodes`). Any `mempolicy_ok=0`,
missing report/nodes, malformed node record, count/id mismatch, or
degraded flag is **not** valid NUMA-aware evidence even if bytes are
correct — report it, don’t median it into aware numbers (the analyzer
enforces this and prints reasons). Pin-only (`mempolicy_ok=0` by
construction) and blind rows remain exempt contrasts. The same audit
must check `timeout_snapshot`/`timeout_stderr_tail` on timeout rows
(actionable stuck-state evidence; descendant cleanup prefers
pidfd+`pidfd_send_signal`, with starttime-verified best-effort fallback
when pidfd is unavailable — a tiny non-atomic check/kill race remains
only on that fallback path) and report failed `cache_drop` rows
separately.

**Interpretation rules (apply to every rental claim):**
- **File vs pipe zero-copy:** file ZC uses `copy_file_range → splice →
  pread/pwrite`; CFR→memfd may return EXDEV/EOPNOTSUPP, falling back
  honestly (`transfer`, `zc_fallbacks`). Pipe ZC is always splice.
  Never call a splice-served or pipe run `copy_file_range`; inspect
  those fields before any ZC comparison.
- **Timing/quantization:** DPL cross-process waits poll in 50 ms
  slices (Bash reactor teardown same ~50 ms quantum); sub-2 s reps
  can show discrete steps. Runtime-targeted ~5 s reps make that <2%.
  Cells <2 s are startup-dominated canaries, never headline/scaling
  evidence. Do not "fix" 50 ms polling blindly.
- **Cleanroom fresh-only:** cleanroom DPL v1 is fresh runs with
  identity map only; resume/checkpoint is declined by the shared
  envelope (in-process fallback, warning) and restart-attach is not
  implemented in the launcher. In-process Python/Bash retain attach.
  Never expect cleanroom cells to resume/attach.
- **Stalled scanner/timeouts:** runner timeout captures descendant
  snapshot (incl. starttime) + stderr tail, prefers pidfd pinning +
  `pidfd_send_signal`, SIGINT-unwinds for protocol abort, then SIGKILLs
  pinned identities after grace. If pidfd is unavailable the fallback
  is starttime-verified `os.kill` best-effort (non-atomic; tiny PID-
  reuse race acknowledged). Inspect those fields and audit orphan
  `frun` PIDs; never broad-kill.
- **Placement:** aware rows need complete positive attestation
  (explicit `placement_degraded=false`, all expected executor node
  records with `started/affinity_ok/mempolicy_ok=1`, matching node
  ids); `mempolicy_ok=0` OR missing/malformed/incomplete attestation
  is excluded fail-closed. Pin-only is expected degraded (exempt);
  physical page ground truth is the live audit. Fake NUMA (all CPUs on
  all nodes) is never physical-NUMA evidence.
- **THP:** tier is only valid when effective enabled+shmem match the
  expected value (runner gate); written but unverified flips are not
  evidence; non-writable sysfs means no-THP tier is skipped.
- **Resources:** 40% memory budget (cgroup-aware), scratch/block/ML
  storage free bytes/inodes, and FD budget are hard preflight gates;
  quota(1) output is advisory metadata only (`quota_enforced=false`).
  Actual write EDQUOT/ENOSPC/EMFILE failures abort with path+resource.
- **DPL overcommit:** fixed in `8071a0f4` (capacity slack per logical
  executor); @8-over-4 now passes both frontends (`test_dpl_overcommit.py`,
  14/14). Old "always fails integrity" notes are superseded.
≥3 integrity failures with the same signature in one phase → pause,
write diagnosis into STATUS.md, commit+push diagnostics, then
continue with the next phase (do not burn hours debugging unless the
operator asks).

## 6. Checkpoint protocol (daemon + manual; spot-critical)

Primary mechanism: `diag/spot_checkpoint.sh` in tmux (§1 step 5).
Every ≤5 min it stages STATUS.md + every outdir's
runs.jsonl/summary.json/env.json + top-level logs/audits (never
`tmp/` scratch, never `git add -A`), commits if changed, and pushes.
It also polls the spot termination metadata every 30 s; on notice it
final-pushes within the 2-minute warning and exits. The runner
flushes runs.jsonl per rep, so staging a live outdir is safe.

Your duties (the daemon cannot know semantics):
- Update STATUS.md at every logical break (batch start/end, spot-test
  decision, phase transitions) and at each poll during long batches
  (active batch, cells done/total, failures so far). The daemon
  picks it up within 5 min — pushes of STATUS alone count.
- Manual push also at every batch end (do not wait for the daemon):
  `git add <outdir> <outdir>.log STATUS.md && git commit && git push`,
  then verify `git ls-remote` == HEAD.
- After a batch's §5 audit passes, delete its `tmp/` scratch
  (`rm -rf <outdir>/tmp` — regenerable; keeps EBS from filling and
  pushes tiny). NEVER delete runs.jsonl/summary.json/env.json.
- If anything looks unstable (disk errors, instance trouble),
  checkpoint immediately — partial results pushed beat complete
  results lost. Check `tmux ls` shows `ckpt` alive at every poll;
  relaunch it if it died.

## 7. STATUS.md template

```markdown
# Rental STATUS (live)
T0 (rental available): <ISO+tz>  T0_EPOCH: <epoch>  T_setup_complete: <ISO+tz>  T_measurement_start: <ISO+tz>
Start commit: <full sha>  Current: <full sha>  Remote: <full sha>  Last push: <ISO+tz/sha>
Branch: WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
Instance: <id> <type> (spot; termination watcher: <tmux ckpt alive|PREEMPTED>)
Host: <hostname>  CPU: <model>  Sockets/cores/threads: <..>  RAM: <..>
Physical NUMA nodes: <n> (NPS: <1|2|4|unknown>)  Distances: <summary>
Chosen logical nodes (spot test): dpl=@<n> legacy=@<n> (medians in Batch log)
THP primary: enabled=<..> shmem=<..> effective=<enabled/shmem> writable=<true|false>  Substrate: <native|apt|prebuilt|container> (<verify result>)
Fallow env: FORKRUN_FALLOW_QUANTUM=<unset(default 8M)|override> FORKRUN_FALLOW_TELEMETRY=<unset|path>
Perf/FlameGraph: perf=<version> paranoid=<n> privilege=<direct|sudo> flamegraph=<dir> profiles=<valid/total reps, SVG path|SKIPPED reason>
Preflight: mempolicy_probe=<ok|eperm|error> fd_soft=<..> fd_hard=<..> fd_req_w192=<..> fd_req_w384=<..> mem_avail_GiB=<..> fixture_budget_40pct_GiB=<..>
Storage: G8_FIXTURE_DIR free=<..> inodes=<..> quota=<..>; G8_MLBENCH_TMPDIR=<path/persistent EBS?> free=<..>
Protocol tests: bash $G8/diag/run_protocol_tests.sh -> <PASSED 5/5 | failure summary>
Manifest: <path> sha256=<..> phys_nodes=<..> cores=<..> rate_scale=<..> target_s=<..>
Active batch: <outdir, cells done/total, seed>  Next: <phase/batch>

## Phase log
- [x] Phase 0 setup/preflight — done <ISO>, notes: …
- [ ] Phase 0.5 node spot test …
- [ ] Phase 1 core …
- [ ] Phase 1b perf flamegraph profiles + fixture prefetch …
## Batch log (per batch: outdir, cells, seed, rc, measured, failures, commit, remote)
- …
## Integrity failures
- <cell> rep<n>: <signature>
## Skipped cells
- <cell>: <exact reason>
## Decisions and deviations
- <anything non-obvious: manifest regenerated because …, ray skipped because …>
## Session restarts
- <time, tmux/processes found, recovery decision>
```

## 8. Recovery (session death AND spot preemption)

Two failure modes, one resume path — STATUS.md + pushed done-sets
are the state; everything else is regenerable.

**Session dies, box lives:** tmux sessions may outlive your opencode
session. A replacement session must read this file + STATUS.md
before acting.
1. Inspect repo state (`git status`, `git log -5`, local vs remote
   SHA). Never reset/clean/rebase away uncommitted work; if local
   and remote differ, determine why first — never force-push.
2. Inspect reality: `tmux ls`, `ps -eo pid,ppid,stat,etime,cmd`.
   For any live runner: which outdir, is its log still growing, is
   it within its cell timeouts? **Do not start a second runner
   until the first is conclusively finished.** Ambiguous process
   state → ask the operator, never kill by guesswork.
3. For every completed-but-unpushed batch: integrity check (§5),
   STATUS update, commit, push, verify remote (§6) — before any
   new work. Relaunch the checkpoint daemon if it died.
4. Resume at the next eligible batch from STATUS.md + git log +
   outdirs + tmux state (all four), never from STATUS.md alone.
   Do not rerun cells merely because the previous session failed
   to record them; ambiguous completion → preserve outputs and
   ask the operator.

**Spot preemption (box dies):** the checkpoint daemon final-pushes
from the termination notice (≤2 min). On the replacement instance:
1. Clone full history, switch to the branch at STATUS.md's
   `Current:` SHA (pushed state includes all outdirs' done-sets).
2. Redo §2 setup fast paths only: THP verify (`--thp-expected` will
   also gate it), substrate build (§2.2), venv (§2.3 — corpora in
   G8_MLBENCH_TMPDIR survive only if that path is a re-attached
   persistent EBS volume; otherwise re-run pregen ~20 min or skip
   competitors if owner prefers; the wrapper validates/repairs partial
   corpora with marker+line count), launch checkpoint daemon.
3. Re-derive T0_EPOCH from STATUS.md (T0 does NOT reset — deadlines
   stay anchored to the original rental start; note the gap in
   STATUS). Resume the ACTIVE batch with its recorded outdir+seed:
   the runner's done-set skips banked reps (tolerant loader handles
   a torn final line from the kill; resource preflight re-runs).
   Fixtures regenerate on first use for selected cells only (untimed
   but real minutes — targeted live-set may take a few minutes to
   write; that's expected, not a hang). Cleanroom DPL v1 is fresh-only
   (no restart-attach; resume/checkpoint declines to in-process with a
   warning) — never expect a cleanroom cell to attach to a dead run.
4. Continue in priority order (§4). If the owner declines relaunch,
   wrap up from pushed results alone (§9) — they are complete by
   construction for every pushed rep. Phase 1b note: raw perf.data
   under `results-rental-perf/tmp/` is local-only and not pushed; if
   preempted before fold, rerun the profiling phase (it is <1 h).
   Fixture prefetch is regenerable; if a fold/prefetch tmux session
   survived, inspect its rc/log before relaunching it.

## 9. Wrap-up (whenever the owner stops the campaign — no fixed clock)

1. Generate `dev/supervisor/WO-NUMA-DPL-RENTAL-PREP-1/RENTAL_RESULTS.md`:
   medians table per (mode × placement × nodes) for discard ceilings
   and yyjson/plugin cells, historical-ML rows (aware vs DPL vs
   dpl@2 vs competitors), worker-scaling knee, Q-sweep knee,
   integrity-failure count, THP state per outdir. Compute medians
   from `runs.jsonl` files with a script — never hand-type numbers.
2. Final commit + push; verify `ls-remote == HEAD` and clean tree.
3. Final STATUS.md entry: what ran, what didn’t, why.

## 10. Troubleshooting quick table

| Symptom | Likely cause | Action |
|---|---|---|
| `import forkrun` fails | substrate missing | §2.2 decision tree |
| `config.h: No such file` | bash headers absent | §2.2 branches 2–4 |
| DPL cells rc=1, stderr shows `set_mempolicy … EPERM` | Docker-like seccomp (unexpected on bare metal) | Aware rows are AFFINITY-ONLY (`mempolicy_ok=0`, invalid aware evidence; analyzer excludes). Fix seccomp or stop/escalate; blind/pinonly only on owner re-scope |
| `forkrun: RLIMIT_NOFILE ...` before workers start | fd guard preflight refused | Raise soft `ulimit -n 65536` in this AND tmux/launch shells; hard limit needs external fix. Never bypass; check `fd_preflight` in env.json |
| Preflight/fixture "exceeds 40% of available memory" | fixture live set over budget | Regenerate manifest with suggested `--target-s` (or lower `--rate-scale`); never resize/raise limits silently. Cgroup limit may be the binding constraint |
| ENOSPC/EDQUOT during fixture/evidence write | scratch/quota exhausted | Runner aborts naming path+resource (`io_error_diagnostic`). Free space or redirect outdir/fixture dir; quota visibility is advisory only (`quota_enforced=false`) — mid-write error is authoritative |
| THP flip permission denied / `--thp-expected` refuses | no sudo or wrong tier | Record actual effective/writable in STATUS; primary requires always/always; skip no-THP tier rather than fake; env.json captures state |
| Runner killed/orphans after timeout | cell timeout fired | Normal: recorded failure with `timeout_snapshot`/`timeout_stderr_tail`/`unwind`; inspect them. Check `pgrep -f frun` between cells; kill exact PIDs only |
| `/dev/shm` full | fixtures + outputs exceed tmpfs | Move `G8_FIXTURE_DIR` to disk path (reselect; preflight memory budget applies to manifest fixtures; reruns regenerate, hashes must match manifest) |
| `G8_MLBENCH_TMPDIR` corpus rejected/regenerated | partial/truncated pregen | Wrapper verifies marker+line count and atomically repairs; ensure persistent EBS mounted if reuse across spot preemption is wanted |
| `ml_corpus budget insufficient` before ML cells | corpus dir free bytes/inodes below requested `ml_*` 5M-record estimate | Free space / point `G8_MLBENCH_TMPDIR` at persistent EBS or scope `ml_variants`; no silent corpus shrink |
| ray cell hangs | ray startup/pathology | Runner timeout contains it; inspect timeout snapshot; recorded fail is acceptable |
| ZC cells slower than twins / CFR absent | CFR EXDEV/EOPNOTSUPP on this fs, or transfer field shows splice/pread | Expected if attested: read `transfer`+`zc_fallbacks`; pipe input is always splice (never CFR). Never "fix" by editing code (frozen campaign) or forcing CFR |
| Cleanroom resume/checkpoint request | cleanroom DPL v1 fresh-only | Shared envelope declines (warn + in-process fallback); restart-attach is not implemented in launcher. In-process paths retain attach |
| `perf record probe failed` / PMU or linux-tools missing | `perf_event_paranoid`, no perf package, or no `sudo -n` when kernel sampling needs it | Install `linux-tools-common`/matching `linux-tools-$(uname -r)` (or `linux-tools-generic`); checked script auto-uses `sudo -n` when paranoid >1. If still blocked, record `SKIPPED — PERF UNAVAILABLE` in STATUS, still run fixture prefetch, and continue; never fabricate a profile |
| `FlameGraph scripts not found` | `~/FlameGraph` missing/pinned checkout absent | Clone `https://github.com/brendangregg/FlameGraph.git` to `$HOME/FlameGraph` and checkout `41fee1f99f9276008b7cd112fca19dc3ea84ac32` (or pass `--flamegraph-dir` / `G8_FLAMEGRAPH_DIR`) |
| `pregenerate_fixtures.py` refuses over 40% budget | dev-style memory budget on rental box / other tmpfs usage | Follow the guard suggestion (lower `--target-s`/manifest regen action per runbook §2; never bypass); record chosen size. Do not start Phase 2 with over-budget fixtures |
