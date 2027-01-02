# Rental STATUS (live)
T0 (rental available): 2027-01-02T17:10:35+00:00  T0_EPOCH: 1798909835  T_setup_complete: 2027-01-02T17:34:32+00:00 (smoke gate PASS)  T_measurement_start: 2027-01-02T17:35:00+00:00 (smoke gate PASS; spot test next)
Start commit: 368c256de4daddbb64d2a23fdcfed3479e6d323a  Current: da06d255a2a3421ea0bcd2f55da0bf45c50be0f7  Remote: verified ls-remote==HEAD at 17:35Z  Last push: 2027-01-02T17:35Z da06d255 (manual smoke PASS); prior 17:31:41Z 095d886e (ckpt), 17:26:40Z 5d056df9, 17:21:38Z a20ed29a. Manual pushes 17:16Z 5ad316b9, 17:17Z 8633a970, 17:24Z 84a15955, 17:35Z da06d255 verified == remote each time. GH_TOKEN not in env; push uses git askpass /home/ubuntu/.config/forkrun/gh-askpass.sh configured by rental_startup.sh.
Branch: WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
Instance: i-0373f8bff2fec991c c7a.metal-48xl (spot; termination watcher: tmux ckpt ALIVE since 17:16:37Z, 300s push / 30s poll)
Host: ip-172-31-5-199  CPU: AMD EPYC 9R14 96-Core Processor  Sockets/cores/threads: 2 / 192 / 192 (1 thread/core)  RAM: 376.03 GiB
Physical NUMA nodes: 2 (diag: node0 0-95, node1 96-191, mems 0-1; NPS1-class presentation, distance=null in diag)  Distances: diag distance=null
Chosen logical nodes (spot test): pending Phase 0.5 (@2/@4/@8 measured)
THP primary: enabled=[always] shmem=[always] effective=always/always writable=false per diag direct check (root-owned sysfs; sudo -n ok so a sudo flip may work in Phase 6 — test then, never now)  Substrate: shipped-prebuilt verified (verify_x86_blobs VERIFY-OK x3; forkrun 0.18.0 import ok; bash headers present so native also possible, not rebuilt)
Fallow env: FORKRUN_FALLOW_QUANTUM=unset(default 8M) FORKRUN_FALLOW_TELEMETRY=unset (verify in every launch shell)
Perf/FlameGraph: perf=7.0.14 paranoid=1 privilege=direct (sudo -n also ok) flamegraph=/home/ubuntu/FlameGraph@41fee1f99f9276008b7cd112fca19dc3ea84ac32 profiles=pending Phase 1b
Preflight: mempolicy_probe=ok fd_soft=65536 fd_hard=65536 fd_req_w192=1284 OK fd_req_w384=2436 OK mem_avail_GiB=370.56 fixture_budget_40pct_GiB=148.26 (no cgroup limit)
Storage: /dev/shm 189G tmpfs (fixtures default /dev/shm/g8-bench-inputs; free 188 GiB before fixtures); /tmp tmpfs 188G; /home/ubuntu ext4 96G total; /mnt/ramdisk tmpfs REMOUNTED to 128G via `sudo -n mount -o remount,size=128G /mnt/ramdisk` (was 16G, insufficient for runner scratch budget t40g needs ~50GiB; recorded deviation, scratch only; contents preserved). G8_MLBENCH_TMPDIR=/home/ubuntu/g8-mlbench-tmp (ext4, corpora moved off ramdisk; symlink .g8-mlbench-tmp -> /home/ubuntu/g8-mlbench-tmp in repo root; pass explicitly to every batch/tmux -e). quota advisory only (quota(1) not installed).
Protocol tests: bash $G8/diag/run_protocol_tests.sh -> not run yet (required only if protocol files change; campaign frozen)
Manifest: dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/BENCHMARK_MANIFEST_RENTAL.json (committed placeholder, to be regenerated after Phase 0.5) sha256=pending phys_nodes=pending cores=pending rate_scale=pending target_s=pending
Spot manifest: BENCHMARK_MANIFEST_RENTAL_SPOT.json sha256=ceda3d4e6528322c5e6f650885a627215ed9d57e46896f4134d3184c780820b4 cells=18 fixture_live=80.0GiB rate_scale=8.304147229638316 (=392.2048736558176/47.23) target_s=5 cores=192
Final-manifest scale probes (phys=2,dpl=2,legacy=2,target-s=5, to /tmp): s=8.3041 REFUSED 330.62GiB>147.59; s=4 REFUSED 289.31GiB; s=2 REFUSED 182.94GiB; s=1.0 ACCEPTED 130.31GiB 247cells (19 fixtures; 43 cells already at 40GiB bucket cap). Final scale chosen after Phase 0.5 rep-time evidence (adjust once within guard if reps off >2x from 5s; <2s cells = startup-dominated canaries, labelled never headlined).
Active batch: Phase 0.5 node spot test — results-rental-spot, 18 cells (discard+yyjson x {legacy,dpl,dplzc} x {@2,@4,@8}, w=192, 2 warmup+3 measured, t40g fixtures W1-t40g+ML-MEDIUM-t40g), seed 20261210, tmux g8-spot started 17:35:58Z, log results-rental-spot.log. Progress 17:47Z: 5/18 cells complete (yyjson-dplzc-n4, discard-dpl-n2, discard-dplzc-n8, yyjson-dplzc-n8, discard-legacy-n8), all rc=0 ok=True, 0 failures; current cell yyjson-dpl-n8 (~2.35 GB/s). Early observation: discard dpl n2 ~1.9 GB/s vs dplzc n8 ~5.1 GB/s vs legacy n8 ~3.4 GB/s; yyjson ~1.9-2.3 GB/s (single-digit scaling vs dev w14 — awaiting full matrix/script analysis). Next: wait rc=0, §5 audit, script-select dpl-nodes/legacy-nodes, regenerate final manifest, Phase 1 Stage0.
NOTE for successor: runner done-set skips ALL recorded (benchmark_id, kind, rep) rows regardless of integrity_status — never reuse an outdir after failed/partial runs; use fresh outdir or archive failed one (smoke attempt1 archived under results-preflight/smoke-attempt1/).

## Phase log
- [x] Phase 0 setup/preflight — preflight/diag/venv/pregen/stage0-build done 17:16-17:30Z; smoke gate attempt 2 PASS 17:34:32Z (all rc=0, 12/12 measured integrity ok). validated branch/start SHA 368c256d, ancestry from f3746867 OK, clean tree at start, THP already [always]/[always], paranoid=1, nofile 65536, substrate+FlameGraph+opencode v2.7.0 verified (rental_startup.sh already-done items NOT redone). numa_balancing=1, governor=performance, steal_jiffies=0, hypervisor=false. Preflight PASS no hard failures (results-preflight.log). Full diag done (results-preflight/diag.json + diag.log): phys=2 nodes (node0 0-95, node1 96-191, NPS1-class), mempolicy probe ok, STREAM parallel payload_GBps_sum=392.2048736558176 → rate_scale=8.304147229638316; single_thread 19.13 GB/s; rung probes: CFR file->memfd EXDEV (errno18) on tmpfs /dev/shm,/tmp and ext4 /home/ubuntu (ZC file cells will splice-fallback, attested via transfer/zc_fallbacks; pipe always splice); sendfile tmpfs 7501/7207 MBps > read+pwrite 4975/5588, ext4 sendfile 6794 < read+pwrite 7265. placement_audit --self-test: ok=true, mbind_ok=false (node1 via affinity+first-touch, mbind denied in self-test proc) — recorded; set_mempolicy probe itself ok (aware evidence valid). perf 7.0.14 works, paranoid=1, FlameGraph pinned. Competitor venv installed (.venv-rental-competitors; datasets 5.2.0 ray 2.61.0 polars 2.2.0 duckdb 2.0.1 pyarrow 27.0.0 xxhash). Shared ML corpora pregen COMPLETE rc=0 in /home/ubuntu/g8-mlbench-tmp (light 5.0M/533MB, medium 5.0M/2.35GB, heavy 5.0M/6.72GB; marker .ml_corpus_manifest.json). Stage0 built: prefault_pipeline sha256 c5de8183…, distributed_faa sha256 5542cf59… (hashes in results-preflight/stage0-build-hashes.json); NOTE rebuild modified tracked stage0/.../distributed_faa/distributed_faa (git M; undecided commit vs restore at wrap-up) and created untracked prefault_pipeline.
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

Fixes applied 17:30Z: (a) moved corpora to /home/ubuntu/g8-mlbench-tmp + symlink .g8-mlbench-tmp; (b) remounted /mnt/ramdisk to 128G via sudo -n (deviation recorded); (c) built stage0 binaries (prefault_pipeline rc=0, distributed_faa rc=0) hashes in results-preflight/stage0-build-hashes.json; (d) archived smoke attempt 1 under results-preflight/smoke-attempt1/ (failed runs.jsonl retained, not deleted; excluded from results-* audit glob).
- 2027-01-02T17:30:39Z §3 smoke attempt 2 in results-smoke (tmux g8-smoke2; exported G8_MLBENCH_TMPDIR=/home/ubuntu/g8-mlbench-tmp HF_HUB_OFFLINE=1 HF_DATASETS_OFFLINE=1; FORKRUN_FALLOW_* unset; ulimit -n 65536; --thp-expected always):
  - smoke1 discard-pylocked-w1-large-dpl-blind-n4-w14-q2M rc=0: measured 5/5 integrity ok, Bps measured = 3.230/3.439/4.268/3.379/4.291 GB/s (median ~3.44 GB/s); fixture W1-t10g hash c8472ff045b0da8a (dev placeholder manifest); elapsed ~2.3-3.1s/rep (in 2-10s target band).
  - smoke2 stage0-base-lazy-n2 rc=0: measured 5/5 integrity ok, Bps = 2.630/2.092/1.919/1.950/1.954 GB/s.
  - smoke3 histml-comp-polars-w28 rc=0 with .venv-rental-competitors/bin/python: measured 2/2 (manifest reps=2) integrity ok, Bps=2.119/1.602 GB/s (median 1.860 GB/s), elapsed 1.11-1.47s (<2s startup-dominated canary, expected for polars; SHORT flag noted). SMOKE3_RC=0, SMOKE_DONE=2027-01-02T17:34:32+00:00.
  - §5 integrity audit results-smoke: measured=12 integrity=0 blind-missing=0 aware-degraded=0; SHORT (<2s)=2 histml-comp-polars-w28. results-smoke/tmp deleted.
- 2027-01-02T17:35:58Z Phase 0.5 spot test started in tmux g8-spot: outdir results-rental-spot, manifest BENCHMARK_MANIFEST_RENTAL_SPOT.json (sha ceda3d4e...), section production, seed 20261210, --thp-expected always; env ulimit -n 65536 + G8_MLBENCH_TMPDIR=/home/ubuntu/g8-mlbench-tmp + HF offline + FORKRUN_FALLOW_* unset; 18 cells x (2 warmup + 3 measured). Fixtures W1-t40g + ML-MEDIUM-t40g generated (80 GiB live on /dev/shm).


## Integrity failures
- none yet

## Skipped cells
- none yet

## Decisions and deviations
- Followed rental_initial_prompt.md: rental_startup.sh already-done items verified only, not redone. GH_TOKEN not in opencode shell env; push auth is via git core.askpass=/home/ubuntu/.config/forkrun/gh-askpass.sh configured by rental_startup.sh (token file not printed; never print it).
- Physical NUMA = 2 from full diag (node0 0-95, node1 96-191; NPS1-class presentation; distance=null in diag). Logical @2/@4/@8 chosen by Phase 0.5 measurement, never assumed.
- DEVIATION 17:30Z: remounted /mnt/ramdisk tmpfs 16G→128G (`sudo -n mount -o remount,size=128G /mnt/ramdisk`) because runner scratch preflight requires max_input_bytes*1.25 (~50GiB for t40g cells) free on outdir filesystem and outdir must be repo-relative for checkpoint daemon/git; scratch only, no measurement tuning. Contents preserved.
- DEVIATION 17:30Z: G8_MLBENCH_TMPDIR moved to /home/ubuntu/g8-mlbench-tmp (ext4; 9.4G corpora) off 16G ramdisk; symlink .g8-mlbench-tmp in repo root (untracked). Always export G8_MLBENCH_TMPDIR=/home/ubuntu/g8-mlbench-tmp in every tmux batch + scripts; HF_HUB_OFFLINE=1 HF_DATASETS_OFFLINE=1 for Phase 2.
- Competitor/mlbench cells MUST run under .venv-rental-competitors/bin/python (runner sys.executable propagates to bench subprocess); running with system python3 made polars emit 0 rows (attempt 1).
- Stage0 rebuild 17:30Z changed tracked binary stage0/dist_ingest/prefault_pipeline/distributed_faa/distributed_faa (git M) and created untracked prefault_pipeline. Not committed yet; decide at wrap-up (record hashes vs restore) — runner uses rebuilt binaries for Stage0.
- Checkpoint daemon tmux ckpt alive; pushes confirmed at 17:21:38Z, 17:26:40Z, 17:31:41Z; remote == local HEAD verified. Manual push at every logical break. Spot watcher polls every 30s; on notice writes PREEMPTED.txt and final-pushes — check log each poll and stop starting batches if PREEMPTED.txt appears.

## Session restarts
- 2027-01-02T17:16Z initial babysitter session start (T0 17:10:35Z from rental-startup.env).
