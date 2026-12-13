# Rental babysitter instructions for the on-rental opencode instance

**Read this whole file first.** You are an opencode agent running on a
rented dual-socket AMD EPYC machine (expected: 2× EPYC 7543, 64 cores /
128 threads, 256 GB RAM, Ubuntu 24.04, NPS1 = 2 NUMA nodes). Your job
is to execute the G8 rental benchmark campaign end-to-end, babysit it
for up to 24 hours, and **push results to GitHub continuously** — the
rental disk is ephemeral and results that exist only on this box are
lost when it expires.

Companion documents in this repo (read them):
- `RENTAL_RUNBOOK.md` (same directory) — the canonical protocol
- `../WO-NUMA-DPL-RENTAL-PREP-1/REPORT.md` — what was prepared, CI status
- `../WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1/FINAL_REPORT.md` — DPL background

## 0. Hard rules

1. **Branch/commit:** `WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`
   at the commit you cloned (verify: `git rev-parse HEAD` must match
   the operator’s stated start commit; record it in STATUS.md).
   Work on this branch only. Never rewrite history, never force-push.
2. **Push after every phase** (§6). If in doubt, push.
3. **Clock:** T0 = moment you start §3. Measurement hard-stop at
   **T+20 h**, wrap-up complete by **T+24 h**, no exceptions.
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
   `GH_TOKEN` (fine-grained, this repo only). Configure:
   ```sh
   export GH_TOKEN=...            # provided by operator, never commit it
   git clone https://x-access-token:${GH_TOKEN}@github.com/jkool702/forkrun.git
   cd forkrun
   git checkout WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
   git rev-parse HEAD             # record in STATUS.md; must be >= f3746867
   ```
   Clone **full history** (no `--depth`) — the release gate’s
   frozen-file check reads git log.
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
   `sudo apt-get install -y libbash-dev` (if the package exists on
   24.04) → `make -f Makefile.substrate python-substrate`
2. **Fedora container:** if docker/podman is available:
   ```sh
   docker run --rm -v $PWD:/src -w /src fedora:44 bash -c \
     'dnf install -y git bash-devel gcc make python3 python3-devel && make -f Makefile.substrate python-substrate'
   ```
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

```sh
sudo pip install --break-system-packages datasets ray polars duckdb 2>&1 | tail -2
python3 -c "import datasets, ray; print('competitor imports ok')"
```
If ray/datasets fail to install, do not burn more than ~20 min on
it: run the competitor phase without them (bench auto-skips missing
systems; cells record no rows → integrity fail with evidence).

### 2.4 Preflight

```sh
bash dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/rental_preflight.sh \
  2>&1 | tee results-preflight.log
```
mkdir `results-preflight/` first if needed; commit+push the log.
Check the topology section: confirm NPS1 (2 nodes) vs NPS4 (8).
If 8: STOP and re-read runbook §1b — generate the manifest with
`--phys-nodes 8` instead and note the change in STATUS.md.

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
- Run from repo root. Each phase = one runner invocation in its own
  outdir, launched inside tmux so it survives your session:
  `tmux new-session -d -s g8 'python3 … 2>&1 | tee <outdir>.log'`
- Poll `tmux attach -t g8` / `tail <outdir>.log` periodically; do not
  busy-wait. Check in every ~30–60 min.
- After each phase: §5 integrity check, §6 checkpoint push.
- Cell selection helpers (print comma-joined ids):
  ```sh
  python3 -c "import json; m=json.load(open('$G8/BENCHMARK_MANIFEST_RENTAL.json')); print(','.join(c['benchmark_id'] for c in m['cells'] if c['benchmark_id'].startswith('wscale-')))"
  ```

### Phase 1 — Core matrix (T+1h → ~T+8h)
```sh
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental --section production --seed 20261210
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-stage0 --section stage0 --seed 20261210
```
(Inject per-cpuset: the manifest generated with `--cores 64
--phys-nodes 2` — verify `BENCHMARK_MANIFEST_RENTAL.json` meta
matches the box; regenerate if the box differs, record why.)
Checkpoint push after production, again after stage0.

### Phase 2 — Worker scaling (~1 h)
```sh
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-wscale --section production --seed 20261211 \
  --cooldown-s 10 --cells <wscale-* ids>
```

### Phase 3 — Q sweep (~45 min)
Same pattern, `--cells <qsweep2-* ids>`, outdir `results-rental-qsweep`.

### Phase 4 — Competitors (~1.5–2 h)
```sh
export HF_HUB_OFFLINE=1 HF_DATASETS_OFFLINE=1
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-comp --section production --seed 20261212 \
  --cells <histml-comp-* ids except ray>
# ray last, only if the import probe in §2.3 passed:
python3 $G8/run_g8_benchmarks.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
  --outdir results-rental-comp --section production --seed 20261212 \
  --cells histml-comp-ray-w28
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
1. **Failure injection suite** (production recovery on this hardware):
   ```sh
   cd python && python3 -m unittest discover -s tests -p "test_dpl_frontend_parity.py"
   cd python && python3 -m unittest discover -s tests -p "test_numa_recovery.py"
   ```
   Record outputs (tee to `results-rental-failures.log`), commit+push.
2. **No-THP spots:** flip THP to `madvise`/`never` (between outdirs
   only), run discard + yyjson aware/blind headline cells into
   `results-rental-nothp`, flip back to `always` immediately after.
3. **Thermal soak:** loop the discard ceiling cell 4–6× with
   `--cooldown-s 10` into `results-rental-soak`; per-run freq/thermal
   evidence is already in the records.
4. **Expanded repeatability:** re-run any Phase 1 subset with gaps.

## 5. Integrity check (after every phase)

```sh
python3 - <<'PY'
import json, collections
for path in ["results-rental/runs.jsonl"]:
    try: rows=[json.loads(l) for l in open(path)]
    except FileNotFoundError: continue
    bad=[r for r in rows if r['warmup_or_measured']=='measured' and not r['integrity_status']]
    print(path, 'measured:', sum(1 for r in rows if r['warmup_or_measured']=='measured'),
          'integrity failures:', len(bad))
    for r in bad[:10]: print('  FAIL', r['benchmark_id'], 'rep', r['repetition'], 'exit', r['exit_status'])
    # attestation spot-checks
    for r in rows:
        ev=r.get('evidence',{})
        rep=ev.get('dpl_report') or {}
        if r.get('placement')=='blind' and rep.get('placement_mode') not in (None,'numa-blind'):
            print('  PLACEMENT MISMATCH', r['benchmark_id'], rep.get('placement_mode'))
PY
```
≥3 integrity failures with the same signature in one phase → pause,
write diagnosis into STATUS.md, commit+push diagnostics, then
continue with the next phase (do not burn hours debugging unless the
operator asks).

## 6. Checkpoint protocol (after every phase, no exceptions)

```sh
git add results-rental results-rental-stage0 results-rental-wscale \
        results-rental-qsweep results-rental-comp results-rental-repeat \
        results-rental-nothp results-rental-soak results-smoke \
        results-preflight.log \
        dev/supervisor/WO-NUMA-DPL-RENTAL-PREP-1/STATUS.md 2>/dev/null
git status --short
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
T0: <ISO timestamp>  Start commit: <sha>  Topology: <numactl summary line>
THP: enabled=<..> shmem=<..>  Substrate strategy: <native|apt|prebuilt|container>

## Phase log
- [x] Phase 0 setup/preflight — done T+0.8h, notes: …
- [ ] Phase 1 core …
## Integrity failures
- <cell> rep<n>: <signature>
## Decisions
- <anything non-obvious: manifest regenerated because …, ray skipped because …>
```

## 8. Wrap-up (by T+24 h, measurement stops T+20 h)

1. Generate `dev/supervisor/WO-NUMA-DPL-RENTAL-PREP-1/RENTAL_RESULTS.md`:
   medians table per (mode × placement × nodes) for discard ceilings
   and yyjson/plugin cells, historical-ML rows (aware vs DPL vs
   dpl@2 vs competitors), worker-scaling knee, Q-sweep knee,
   integrity-failure count, THP state per outdir. Compute medians
   from `runs.jsonl` files with a script — never hand-type numbers.
2. Final commit + push; verify `ls-remote == HEAD` and clean tree.
3. Final STATUS.md entry: what ran, what didn’t, why.

## 9. Troubleshooting quick table

| Symptom | Likely cause | Action |
|---|---|---|
| `import forkrun` fails | substrate missing | §2.2 decision tree |
| `config.h: No such file` | bash headers absent | §2.2 branches 2–4 |
| DPL cells rc=1, stderr shows `set_mempolicy … EPERM` | Docker-like seccomp (unexpected on bare metal) | Degradation is automatic; cells still valid — check report `mempolicy_ok=0` and note it |
| THP flip permission denied | no sudo | Record actual THP in STATUS; proceed (env.json captures it) |
| Runner killed/orphans after timeout | cell timeout fired | Normal: recorded failure. Check `pgrep -f frun` between cells; kill exact PIDs only |
| `/dev/shm` full | fixtures + outputs exceed tmpfs | Move `G8_FIXTURE_DIR` to disk path (reruns regenerate; hashes must match manifest) |
| ray cell hangs | ray startup/pathology | Runner timeout (1800 s) contains it; recorded fail is acceptable |
