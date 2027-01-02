# Rental STATUS (live)
T0 (rental available): 2027-01-02T17:10:35+00:00  T0_EPOCH: 1798909835  T_setup_complete: pending  T_measurement_start: pending
Start commit: 368c256de4daddbb64d2a23fdcfed3479e6d323a  Current: 368c256de4daddbb64d2a23fdcfed3479e6d323a  Remote: pending-first-push  Last push: pending
Branch: WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
Instance: i-0373f8bff2fec991c c7a.metal-48xl (spot; termination watcher: launching tmux ckpt at setup)
Host: ip-172-31-5-199  CPU: AMD EPYC 9R14 96-Core Processor  Sockets/cores/threads: 2 / 192 / 192 (1 thread/core)  RAM: 376 GiB (384 GiB class)
Physical NUMA nodes: 2 preliminary from /sys/devices/system/node/online=0-1 (node0 0-95, node1 96-191; NPS pending diag)  Distances: pending diag (per-node files)
Chosen logical nodes (spot test): pending Phase 0.5
THP primary: enabled=[always] shmem=[always] effective=always/always writable=true-via-sudo-n (sudo -n ok; files root-owned)  Substrate: prebuilt/native-verified (verify_x86_blobs VERIFY-OK x3; forkrun 0.18.0 import ok; lib+cleanroom present from rental_startup.sh, not rebuilt)
Fallow env: FORKRUN_FALLOW_QUANTUM=unset(default 8M) FORKRUN_FALLOW_TELEMETRY=unset (verify in every launch shell)
Perf/FlameGraph: perf=7.0.14 paranoid=1 privilege=direct (sudo -n also ok) flamegraph=/home/ubuntu/FlameGraph@41fee1f99f9276008b7cd112fca19dc3ea84ac32 profiles=pending Phase 1b
Preflight: mempolicy_probe=pending fd_soft=65536 fd_hard=65536 fd_req_w192=pending fd_req_w384=pending mem_avail_GiB=~370 fixture_budget_40pct_GiB=pending (preflight is cgroup-aware)
Storage: G8_FIXTURE_DIR=pending free/inodes from preflight; G8_MLBENCH_TMPDIR=pending ($PWD/.g8-mlbench-tmp default per babysitter §2.3)
Protocol tests: bash $G8/diag/run_protocol_tests.sh -> not run yet (required only if protocol files change; campaign frozen)
Manifest: dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/BENCHMARK_MANIFEST_RENTAL.json (committed placeholder, to be regenerated after Phase 0.5) sha256=pending phys_nodes=pending cores=pending rate_scale=pending target_s=pending
Active batch: none (setup)  Next: checkpoint daemon, competitor venv+corpora pregen (§2.3), preflight+full diag (§2.4), smoke gate (§3)

## Phase log
- [ ] Phase 0 setup/preflight — in progress 2027-01-02T17:16Z: validated branch/start SHA 368c256d, ancestry from f3746867 OK, clean tree, THP already [always]/[always], paranoid=1, nofile 65536, substrate+FlameGraph+opencode v2.7.0 verified (rental_startup.sh already-done items NOT redone). numa_balancing=1, governor=performance.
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

## Integrity failures
- none yet

## Skipped cells
- none yet

## Decisions and deviations
- Followed rental_initial_prompt.md: rental_startup.sh already-done items verified only, not redone. GH_TOKEN not in opencode shell env; push auth is via git core.askpass=/home/ubuntu/.config/forkrun/gh-askpass.sh configured by rental_startup.sh (token file not printed).
- Physical NUMA preliminary = 2 (sysfs online 0-1); final phys count + NPS only from full diag. Logical @2/@4/@8 chosen by Phase 0.5 measurement, never assumed.

## Session restarts
- 2027-01-02T17:16Z initial babysitter session start (T0 17:10:35Z from rental-startup.env).
