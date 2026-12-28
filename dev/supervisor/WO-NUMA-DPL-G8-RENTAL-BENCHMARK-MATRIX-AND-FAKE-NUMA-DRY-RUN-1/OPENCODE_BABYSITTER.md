# Rental babysitter instructions for the on-rental opencode instance

**Read this whole file first.** You are an opencode agent running on a
rented AMD EPYC 9575F machine (**single socket, 64 Zen 5 cores /
128 threads**, Ubuntu 24.04; NUMA presentation depends on the BIOS
NPS setting — NPS1 = 1 node, NPS2 = 2, NPS4 = 4, all within the one
socket). The rental is **~10–12 hours** (plan against 10: measurement
stops at **T+8h**, wrap-up complete by **T+10h**; a 12h rental buys
slack, never new scope). Your job is to execute the campaign in the
owner's priority order — **(1) Stage0 tests, (2) comparative
benchmarks (forkrun high-throughput modes vs competitors),
(3) resilience testing, (4) parameter sweeps for default tuning** —
and **push results to GitHub continuously** — the rental disk is
ephemeral and results that exist only on this box are lost when it
expires.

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
2. **Push after every completed batch** (§6), not merely after a
   phase. Prefer batches of ~30–60 min. Never stage an outdir its
   runner is actively writing. If in doubt, push.
3. **Clock:** T0 = when the rental machine first became available
   to the operator (not when your session starts). Record T0,
   setup-complete, and measurement-start timestamps (ISO-8601)
   in STATUS.md. Measurement hard-stop **T0+8 h**, wrap-up complete
   by **T0+10 h**, no exceptions (if the rental is 12 h, the extra
   2 h is buffer for overruns/wrap-up — never scope for new cells
   started after T+8h). Do not start a batch unlikely to finish
   inside the remaining measurement window. Priority order is
   law when time presses: Stage0 → comparative benchmarks →
   resilience → sweeps (sweeps are cut first, §4).
4. **Never flip THP mid-outdir.** THP changes only between outdirs.
5. **Never run benchmark sections concurrently.** Sequential only.
6. **Never broad-kill processes** (`pkill`, `killall`). The runner
   cleans up its own children; if an orphan survives, kill by exact
   PID from `runs.jsonl`/ps only.
7. **Integrity failures are data, not disasters:** they are recorded
   in `runs.jsonl`, never discarded or retried silently. Continue
   with other cells; diagnose between phases.

## 1. Access and clone (do first, ~15 min)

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
   `T0_EPOCH=$(date -d "$T0_ISO" +%s)`). All absolute deadlines
   (T+8h hard stop, soak stop) are computed FROM T0_EPOCH — never
   from launch time of an individual phase.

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
denied, record actual values as a qualification and proceed —
env.json captures THP state per outdir either way — but never
skip attempting it, and never flip THP later except per §4
Phase 5 (between outdirs, trap-guarded restore).

```sh
sudo apt-get update
sudo apt-get install -y gcc make git python3 python3-dev python3-pip \
    numactl elfutils tmux util-linux xxhash python3-xxhash
# xxhash: runner content hashes (xxh3_128 via python3-xxhash, else the
# xxhsum CLI, else sha256 fallback — graceful but ~12x slower per
# invocation; see runbook §4). If python3-xxhash is unavailable in the
# release's repos, the venv pip install below covers venv launches.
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
export G8_MLBENCH_TMPDIR="$PWD/.g8-mlbench-tmp"
mkdir -p "$G8_MLBENCH_TMPDIR"
FORKRUN_PREGEN_DIR="$G8_MLBENCH_TMPDIR" python \
  python/benchmarks/ml/bench_ml_pipeline.py --only-system __pregen__ \
  --records 5000000 --variants light,medium,heavy --workers 28 \
  --tmpdir "$G8_MLBENCH_TMPDIR"
ls -la "$G8_MLBENCH_TMPDIR"   # ml_light/medium/heavy.jsonl must exist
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
Check the topology section: the 9575F is single-socket; diag reports
the node count its NPS setting exposes (NPS1=1, NPS2=2, NPS4=4).
**Regenerate the rental manifest on-box from the diag result
before Phase 1** (`--cores 128 --phys-nodes <diag count>
--runtime-target --rates $G8/fulldry_cell_rates.json
--rate-scale <diag payload_GBps_sum / 47.23> --target-s 5`, record
the diff + sha256 in STATUS.md; runbook §1b/§2/§3). Runtime-targeted
sizing sizes each cell for a ~5 s rep from FULLDRY-measured rates;
verify the printed fixture live-set fits G8_FIXTURE_DIR. If NPS1 (1 node):
proceed — `@2`/`@4` cells run as logical-sharding cells on the one
physical node and blind-vs-aware placement deltas are expected
~0 (label them as such; §10 criterion 1 is scored as written
against the actual topology). Do not change BIOS/NPS mid-rental.

Immediately after preflight, run the Tier-0 diag pack in full
(preflight runs only its `--quick` delegation): rung probes decide
whether zero-copy cells exercise CFR or the splice fallback on this
filesystem, `numa_balancing` state gates placement claims, and the
STREAM ceiling is the denominator for runbook §10 criterion 2.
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

The runner generates fixtures itself on first use (tmpfs
`/dev/shm/g8-bench-inputs`, ~20 GiB live set — fine on 256 GB).
Run one fast cell per section as a smoke gate:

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
Both must rc=0 with integrity ok in `runs.jsonl`. If a smoke fails,
diagnose the environment (substrate? THP? memory?) before proceeding.
Commit+push smoke results.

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
  busy-wait. Check in every ~30–60 min.
- After each phase: §5 integrity check, §6 checkpoint push.
- Cell selection helpers (print comma-joined ids):
  ```sh
  python3 -c "import json; m=json.load(open('$G8/BENCHMARK_MANIFEST_RENTAL.json')); print(','.join(c['benchmark_id'] for c in m['cells'] if c['benchmark_id'].startswith('wscale-')))"
  ```

### Phase 1 — Stage0 tests (T+~1h → ~T+1.75h) [PRIORITY 1]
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

### Phase 2 — Comparative benchmarks, high-throughput focus (~3.5 h) [PRIORITY 2]
The full comparative set at sustained sizes only: production cells
whose ids carry `-large-` or `-p2g-` (≥2 GiB — discard ceilings,
plugin/yyjson high-throughput modes, legacy/DPL/ZC/blind twins)
**plus** all `histml-comp-*` competitor cells. `medium` (256 MiB,
startup-dominated) cells are **excluded here** (fill only, below) —
on a 10 h clock they measure startup, not throughput.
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
# split $CORE_IDS into ~30-45 min batches (keep histml-comp cells in
# ONE batch: corpora pre-generated once in §2.3 into the shared
# G8_MLBENCH_TMPDIR — export it in every launch shell / tmux -e).
# NOTE: the runner shuffles cells by seed within a batch, so duration
# ordering needs separate batches: fast first (forkrun-udf, polars,
# duckdb, rayfast), slow last (pool, executor, hf, serial — serial
# alone measured ~1 h class). Ray stays its own last batch below.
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
that cell has reps=1/timeout=7200 by design; do not kill it early
(but do not start it after T+6.5h — it eats the resilience window).
Checkpoint push **after every batch** (§6).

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

### Phase 5 — Fill remaining measurement time (only inside T+8h)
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
   # … run cells … then: trap - EXIT INT TERM; restore_primary_thp
   cat /sys/kernel/mm/transparent_hugepage/enabled \
       /sys/kernel/mm/transparent_hugepage/shmem_enabled  # must show [always]
   ```
   FULLDRY note: the dev-host attempt was permission-denied (root-owned
   sysfs, no sudo path exercised) — this tier is protocol-ready but
   locally unexercised; its first real execution is on the rental.
3. **Multi-hour soak:** loop the headline trio (discard aware,
   discard blind, yyjson aware at phys nodes) with the parameterized
   loop script — each iteration is a fresh outdir+seed so reps never
   collapse via done-set skipping; per-rep freq/thermal evidence is
   in the records. Budget it as fill: run until T+7.5h or
   `DURATION_MIN` elapses, checkpoint-committing every ~6 iterations:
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
A record with any executor `mempolicy_ok=0` is **not** valid
NUMA-aware evidence even if its bytes are correct — report it,
don’t median it into aware numbers.
≥3 integrity failures with the same signature in one phase → pause,
write diagnosis into STATUS.md, commit+push diagnostics, then
continue with the next phase (do not burn hours debugging unless the
operator asks).

## 6. Checkpoint protocol (after every batch, no exceptions)

```sh
git check-ignore -v <completed-outdir> || true   # if ignored, use git add -f for that exact path only
git add <completed-outdir> <outdir>.log \
        dev/supervisor/WO-NUMA-DPL-RENTAL-PREP-1/STATUS.md
git status --short
git diff --cached --check && git diff --cached --stat   # inspect: only authorized results staged, never git add -A
git commit -m "rental: phase <N> <name> results (T+<h>h)"
git push origin WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
git ls-remote origin WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
git rev-parse HEAD   # must match ls-remote
```
Update STATUS.md *before* committing (phase, clock, cells done,
failures, decisions, next phase). If anything looks unstable
(disk errors, instance trouble), checkpoint immediately — partial
results pushed beat complete results lost.

## 7. STATUS.md template

```markdown
# Rental STATUS (live)
T0 (rental available): <ISO+tz>  T_setup_complete: <ISO+tz>  T_measurement_start: <ISO+tz>
Start commit: <full sha>  Current: <full sha>  Remote: <full sha>
Branch: WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
Host: <hostname>  CPU: <model>  Sockets/cores/threads: <..>  RAM: <..>
Physical NUMA nodes: <n> (NPS: <1|2|4|unknown>)  Distances: <summary>
THP primary: enabled=<..> shmem=<..>  Substrate: <native|apt|prebuilt|container> (<verify result>)
Manifest: <path> sha256=<..> phys_nodes=<..> cores=<..>

## Phase log
- [x] Phase 0 setup/preflight — done T+0.8h, notes: …
- [ ] Phase 1 core …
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

## 8. Recovery if your session dies

The box and its tmux sessions may outlive your opencode session. A
replacement session must read this file + STATUS.md before acting.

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
   new work.
4. Resume at the next eligible batch from STATUS.md + git log +
   outdirs + tmux state (all four), never from STATUS.md alone.
   Do not rerun cells merely because the previous session failed
   to record them; ambiguous completion → preserve outputs and
   ask the operator.

## 9. Wrap-up (complete by T+10 h, measurement stops T+8 h)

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
| DPL cells rc=1, stderr shows `set_mempolicy … EPERM` | Docker-like seccomp (unexpected on bare metal) | Degradation is automatic; cells still valid — check report `mempolicy_ok=0` and note it |
| THP flip permission denied | no sudo | Record actual THP in STATUS; proceed (env.json captures it) |
| Runner killed/orphans after timeout | cell timeout fired | Normal: recorded failure. Check `pgrep -f frun` between cells; kill exact PIDs only |
| `/dev/shm` full | fixtures + outputs exceed tmpfs | Move `G8_FIXTURE_DIR` to disk path (reruns regenerate; hashes must match manifest) |
| ray cell hangs | ray startup/pathology | Runner timeout (1800 s) contains it; recorded fail is acceptable |
| ZC cells slower than twins | copy_file_range generic-copy path on this kernel/fs (measured −12…−20% on the dev host) | Expected measurement, not a failure. Confirm report `transfer`/`zc_fallbacks` before concluding; never "fix" by editing code (frozen campaign) |
