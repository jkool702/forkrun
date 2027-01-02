# Rental STATUS (live)
T0 (rental available): 2027-01-02T17:10:35+00:00  T0_EPOCH: 1798909835  T_setup_complete: pending  T_measurement_start: pending
Start commit: 368c256de4daddbb64d2a23fdcfed3479e6d323a  Current: 5ad316b9f3ac2ef22a66c367e8ef0aaf07342f22  Remote: 5ad316b9f3ac2ef22a66c367e8ef0aaf07342f22 (verified ls-remote==HEAD)  Last push: 2027-01-02T17:16Z 5ad316b9
Branch: WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
Instance: i-0373f8bff2fec991c c7a.metal-48xl (spot; termination watcher: tmux ckpt ALIVE since 17:16:37Z, 300s push / 30s poll)
Host: ip-172-31-5-199  CPU: AMD EPYC 9R14 96-Core Processor  Sockets/cores/threads: 2 / 192 / 192 (1 thread/core)  RAM: 376.03 GiB
Physical NUMA nodes: 2 (diag: node0 0-95, node1 96-191, mems 0-1; NPS1-class presentation, distance=null in diag)  Distances: diag distance=null
Chosen logical nodes (spot test): pending Phase 0.5 (@2/@4/@8 measured)
THP primary: enabled=[always] shmem=[always] effective=always/always writable=false per diag direct check (root-owned sysfs; sudo -n ok so a sudo flip may work in Phase 6 — test then, never now)  Substrate: shipped-prebuilt verified (verify_x86_blobs VERIFY-OK x3; forkrun 0.18.0 import ok; bash headers present so native also possible, not rebuilt)
Fallow env: FORKRUN_FALLOW_QUANTUM=unset(default 8M) FORKRUN_FALLOW_TELEMETRY=unset (verify in every launch shell)
Perf/FlameGraph: perf=7.0.14 paranoid=1 privilege=direct (sudo -n also ok) flamegraph=/home/ubuntu/FlameGraph@41fee1f99f9276008b7cd112fca19dc3ea84ac32 profiles=pending Phase 1b
Preflight: mempolicy_probe=ok fd_soft=65536 fd_hard=65536 fd_req_w192=1284 OK fd_req_w384=2436 OK mem_avail_GiB=370.56 fixture_budget_40pct_GiB=148.26 (no cgroup limit)
Storage: /dev/shm free=188.01 GiB inodes=49286773; /tmp(tmpfs) free=187.99 GiB inodes=1048551; /home/ubuntu ext4 free=92.93 GiB; quota advisory only (quota(1) not installed, discoverable=false); G8_MLBENCH_TMPDIR=pending ($PWD/.g8-mlbench-tmp default per babysitter §2.3)
Protocol tests: bash $G8/diag/run_protocol_tests.sh -> not run yet (required only if protocol files change; campaign frozen)
Manifest: dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/BENCHMARK_MANIFEST_RENTAL.json (committed placeholder, to be regenerated after Phase 0.5) sha256=pending phys_nodes=pending cores=pending rate_scale=pending target_s=pending
Spot manifest: BENCHMARK_MANIFEST_RENTAL_SPOT.json sha256=ceda3d4e6528322c5e6f650885a627215ed9d57e46896f4134d3184c780820b4 cells=18 fixture_live=80.0GiB rate_scale=8.304147229638316 (=392.2048736558176/47.23) target_s=5 cores=192
Final-manifest scale probes (phys=2,dpl=2,legacy=2,target-s=5, to /tmp): s=8.3041 REFUSED 330.62GiB>147.59; s=4 REFUSED 289.31GiB; s=2 REFUSED 182.94GiB; s=1.0 ACCEPTED 130.31GiB 247cells (19 fixtures; 43 cells already at 40GiB bucket cap). Final scale chosen after Phase 0.5 rep-time evidence (adjust once within guard if reps off >2x from 5s; <2s cells = startup-dominated canaries, labelled never headlined).
Active batch: smoke gate (results-smoke; tmux g8-smoke; attempt 1 failed, see Batch log)  Next: fix scratch+stage0+venv smoke blockers, rerun smoke, Phase 0.5 spot test -> final manifest regen

## Phase log
- [ ] Phase 0 setup/preflight — in progress 2027-01-02T17:16Z: validated branch/start SHA 368c256d, ancestry from f3746867 OK, clean tree, THP already [always]/[always], paranoid=1, nofile 65536, substrate+FlameGraph+opencode v2.7.0 verified (rental_startup.sh already-done items NOT redone). numa_balancing=1, governor=performance. Preflight PASS no hard failures (results-preflight.log). Full diag done (results-preflight/diag.json): phys=2 nodes, mempolicy ok, STREAM parallel payload_GBps_sum=392.20 → rate_scale_STEEP=392.20/47.23=8.3041; rung probes: CFR file->memfd EXDEV (errno18) on tmpfs+ext4 (ZC file cells will splice-fallback, attested via transfer/zc_fallbacks; pipe always splice); sendfile tmpfs 7501/7207 MBps > read+pwrite 4975/5588, ext4 sendfile 6794 < read+pwrite 7265. placement_audit --self-test: ok=true, mbind_ok=false (node1 via affinity+first-touch, mbind denied in self-test proc) — recorded; set_mempolicy probe itself is ok. Competitor venv install running in tmux g8-venv.
- [ ] Phase 0.5 node spot test …
- [ ] Phase 1 Stage0 …
- [ ] Phase 1b perf flamegraph profiles + fixture prefetch …
- [ ] Phase 2 comparative core + Phase 2b pipe …
- [ ] Phase 3 resilience …
- [ ] Phase 4 competitors (time-boxed, droppable) …
- [ ] Phase 5 parameter sweeps …
- [ ] Phase 6 owner-gated fill …

## Batch log (per batch: outdir, cells, seed, rc, measured, failures, commit, remote)
- 2027-01-02T17:16Z setup validation: repo at 368c256d on correct branch, clean, ancestor-of-baseline check OK. No batches yet.
- 2027-01-02T17:17-17:24Z §2.3 competitor venv: .venv-rental-competitors installed; imports OK datasets 5.2.0 ray 2.61.0 polars 2.2.0 duckdb 2.0.1 xxhash (initial venv-install.log had only a shell-quoting SyntaxError in the final echo). Shared ML corpora pregen rc=0 in .g8-mlbench-tmp (light 5.0M/533MB, medium 5.0M/2.35GB, heavy 5.0M/6.72GB; marker .ml_corpus_manifest.json).
- 2027-01-02T17:23Z §3 smoke attempt 1 (results-smoke, seed default, G8_MLBENCH_TMPDIR=$PWD/.g8-mlbench-tmp): FAILED 3 ways (all environment, no data):
  1) smoke1 discard-pylocked-w1-large-dpl-blind-n4-w14-q2M rc=1 before running: runner scratch preflight refused results-smoke/tmp on /mnt/ramdisk: free 5.67 GiB < required 12.5 GiB (16G tmpfs /mnt/ramdisk holds 9.4G .g8-mlbench-tmp; repo-root outdir required by checkpoint daemon).
  2) smoke2 stage0-base-lazy-n2 rc=1: stage0 binaries not built (FileNotFoundError stage0/dist_ingest/prefault_pipeline/prefault_pipeline) — must run runbook §3 stage0 make first. One warmup row recorded in runs.jsonl with integrity=false (no measured rows).
  3) smoke3 histml-comp-polars-w28 rc=1 every rep, rows=[] CSV header only (~33s/rep): launched via system python3, NOT the competitor venv (polars unavailable to bench). MUST launch competitor/mlbench cells with .venv-rental-competitors/bin/python. Reps recorded in runs.jsonl as integrity=false (data rows 0, warmup). tmux g8-smoke still finishing final reps.

Planned fixes (not yet applied):
- Move G8_MLBENCH_TMPDIR off /mnt/ramdisk to /home/ubuntu/g8-mlbench-tmp (ext4, 93G free) so ramdisk frees to ~15G; enlarge /mnt/ramdisk scratch (remount tmpfs larger via sudo -n, record deviation) since t40g cells need ~50GiB scratch in repo-root outdir.
- Build stage0 binaries: make -C stage0/dist_ingest/prefault_pipeline && make -C stage0/dist_ingest/prefault_pipeline/distributed_faa (record hashes).
- Rerun smoke with venv python for histml-comp-polars-w28.


## Integrity failures
- none yet

## Skipped cells
- none yet

## Decisions and deviations
- Followed rental_initial_prompt.md: rental_startup.sh already-done items verified only, not redone. GH_TOKEN not in opencode shell env; push auth is via git core.askpass=/home/ubuntu/.config/forkrun/gh-askpass.sh configured by rental_startup.sh (token file not printed).
- Physical NUMA preliminary = 2 (sysfs online 0-1); final phys count + NPS only from full diag. Logical @2/@4/@8 chosen by Phase 0.5 measurement, never assumed.

## Session restarts
- 2027-01-02T17:16Z initial babysitter session start (T0 17:10:35Z from rental-startup.env).
