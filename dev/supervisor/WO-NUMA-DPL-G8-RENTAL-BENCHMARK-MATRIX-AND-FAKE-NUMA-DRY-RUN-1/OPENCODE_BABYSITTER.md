# Rental babysitter instructions for the on-rental opencode instance

**Read this whole file first.** You are an opencode agent running on a
rented dual-socket AMD EPYC machine (expected: 2× EPYC 7543, 64 cores /
128 threads, 256 GB RAM, Ubuntu 24.04, NPS1 = 2 NUMA nodes). Your job
is to execute the G8 rental benchmark campaign end-to-end, babysit it
for up to 24 hours, and **push results to GitHub continuously** — the
rental disk is ephemeral and results that exist only on this box are
lost when it expires.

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
   in STATUS.md. Measurement hard-stop **T0+20 h**, wrap-up by
   **T0+24 h**, no exceptions. Do not start a batch unlikely to
   finish inside the remaining measurement window.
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
4. Record T0 (wall-clock start) in STATUS.md.

## 2. System preparation (~30 min)

```sh
sudo apt-get update
sudo apt-get install -y gcc make git python3 python3-dev python3-pip \
    numactl elfutils tmux util-linux
```

### 2.1 THP (needs sudo)

```sh
echo always | sudo tee /sys/kernel/mm/transparent_hugepage/enabled
echo always | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled
cat /sys/kernel/mm/transparent_hugepage/enabled
cat /sys/kernel/mm/transparent_hugepage/shmem_enabled
```
Both must read `[always]`. Record in STATUS.md. If sudo is
unavailable, record actual values and proceed — env.json captures
THP state per outdir either way, but note it as a qualification.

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

### 2.3 Competitor dependencies (only needed for Phase 4)

Use an isolated venv (never `sudo pip` into system Python). The
runner must be launched **with the venv python** for Phase 4 so
bench subprocesses inherit it (`sys.executable` propagates):

```sh
python3 -m venv .venv-rental-competitors
source .venv-rental-competitors/bin/activate
python -m pip install --upgrade pip
python -m pip install datasets ray polars duckdb
python -c "import datasets, ray, polars, duckdb; print('competitor imports ok')"
```
Note: `datasets` here is the HF *processing library*, not a
downloaded dataset — the bench corpora are generated locally by
its pregen step, so offline mode needs no dataset cache. Set
`HF_HUB_OFFLINE=1 HF_DATASETS_OFFLINE=1` for Phase 4 anyway (no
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
Check the topology section: confirm NPS1 (2 nodes) vs NPS4 (8).
If 8: STOP and re-read runbook §1b — generate the manifest with
`--phys-nodes 8` instead and note the change in STATUS.md.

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

### Phase 1 — Core matrix (T+1h → ~T+8h)
**Cell selection must be explicit.** An unfiltered
`--section production` run would also sweep in the separately
scheduled groups (`wscale-*`, `qsweep2-*`, `histml-comp-*`).
Select core IDs (everything else), verify them against the
manifest, split into ~30–60 min batches, one outdir per batch:

```sh
CORE_IDS=$(python3 -c "
import json
m=json.load(open('$G8/BENCHMARK_MANIFEST_RENTAL.json'))
excl=('wscale-','qsweep2-','histml-comp-')
print(','.join(c['benchmark_id'] for c in m['cells']
      if c['mode']!='stage0' and not c['benchmark_id'].startswith(excl)))")
# split $CORE_IDS into batches of ~15 cells; per batch:
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-core-01 --section production --seed 20261210 \
  --cells "$BATCH01"
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-stage0 --section stage0 --seed 20261210
```
Checkpoint push **after every batch** (§6). **Cell-size policy
(owner direction):** if the clock presses, cut `medium` (256 MiB,
startup-dominated) cells first — protect `large`/`p2g` (≥2 GiB)
sustained cells and Phase 6 failure injection. Note: `histml-*`
cells live in their batch's outdir, so the bench corpus pregen
(~7 min) is paid once per outdir containing them — keep histml
cells together in one batch to pay it once.
(Inject per-cpuset: the manifest generated with `--cores 64
--phys-nodes 2` — verify `BENCHMARK_MANIFEST_RENTAL.json` meta
matches the box; regenerate if the box differs, record why.)

### Phase 2 — Worker scaling (~1 h)
```sh
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-wscale --section production --seed 20261211 \
  --cooldown-s 10 --cells <wscale-* ids>
```

### Phase 3 — Q sweep (~45 min)
Same pattern, `--cells <qsweep2-* ids>`, outdir `results-rental-qsweep`.

### Phase 4 — Competitors (~1.5–2 h)
Launch the runner **with the venv python** (§2.3) so bench
subprocesses inherit the competitor deps via `sys.executable`:
```sh
source .venv-rental-competitors/bin/activate
export HF_HUB_OFFLINE=1 HF_DATASETS_OFFLINE=1
python $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-comp --section production --seed 20261212 \
  --cells <histml-comp-* ids except ray>
# ray last, only if the import probe in §2.3 passed:
python $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-comp-ray --section production --seed 20261212 \
  --cells histml-comp-ray-w28
deactivate
```
Serial-heavy legitimately takes ~1 h for its single invocation —
that cell has reps=1/timeout=7200 by design; do not kill it early.

### Phase 5 — Headline repeats (second seed, ~30–45 min)
Pick from `results-rental/summary.json`: best worker level per mode
from Phase 2 and best Q from Phase 3; re-run the aware/blind/legacy
headline cells (discard ceilings + yyjson) at those optima with
`--seed 20261213` into `results-rental-repeat`. If Phase 2/3 were
skipped for time, repeat the Phase 1 headline pairs (discard +
yyjson aware/blind at both `@2` and `@4`) instead.

### Phase 6 — Fill remaining time, in this priority order
1. **Failure injection suite FIRST among fill items** (production
   recovery on this hardware — headline resilience evidence for the
   AI/ML audience: deliberate mid-stream worker kills at sustained
   throughput, byte-exact output, ms-scale recovery):
   ```sh
   cd python && python3 -m unittest discover -s tests -p "test_resilience_headline.py"
   cd python && python3 -m unittest discover -s tests -p "test_dpl_frontend_parity.py"
   cd python && python3 -m unittest discover -s tests -p "test_numa_recovery.py"
   cd python && python3 -m unittest discover -s tests -p "test_dpl_zero_copy.py"
   cd python && python3 -m unittest discover -s tests -p "test_dpl_numa_blind.py"
   python3 diag/soak_exactness.py --iterations 300 --seed 7 --log results-rental-soak.log
   ```
   `test_resilience_headline` prints its numbers
   (`forkrun_clean`/`forkrun_killed`/`processpool_clean` MB/s +
   max recovery gap) — capture that line into the report verbatim.
   With time remaining, extend the headline shape to a W1-large
   stream (10 GiB fixture, same kill payload pattern) as a manual
   demo run into `results-rental-failures/`.
   Record outputs (tee to `results-rental-failures.log`), commit+push.
2. **No-THP spots:** flip THP to `madvise`/`never` (between outdirs
   only), run discard + yyjson aware/blind headline cells into
   `results-rental-nothp`, flip back to `always` immediately after.
   Guard the restore with a trap so an interrupted shell cannot
   leave the box in the wrong treatment:
   ```sh
   restore_primary_thp() {
       echo always | sudo tee /sys/kernel/mm/transparent_hugepage/enabled >/dev/null
       echo always | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled >/dev/null
   }
   trap restore_primary_thp EXIT INT TERM
   # … flip, run, verify … then: trap - EXIT INT TERM; restore_primary_thp
   ```
3. **Thermal soak:** loop the discard ceiling cell 4–6× with
   `--cooldown-s 10` into `results-rental-soak`; per-run freq/thermal
   evidence is already in the records.
4. **Expanded repeatability:** re-run any Phase 1 subset with gaps.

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
Physical NUMA nodes: <n> (NPS: <1|4|unknown>)  Distances: <summary>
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

## 9. Wrap-up (by T+24 h, measurement stops T+20 h)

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
