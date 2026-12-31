# FULLDRY STATUS — rental dry run on dev host (2026-12-26)

Purpose: execute the complete rental sequence (RENTAL_RUNBOOK.md +
OPENCODE_BABYSITTER.md) on the dev host to (1) measure real time per
test/stage for planning the 10–12 h rental, (2) produce a complete
example of the rental's results artifacts. Results here are
fake-NUMA dev-host evidence, NOT physical-NUMA evidence.

Host: i9-7940X, 28 threads, single socket, fake NUMA 4 nodes
(all CPUs on every node), 125 GiB RAM, /dev/shm 63 GiB.
Start commit: 148a494275aa90ff7edcccac4636047d9ca50f98
Manifest: BENCHMARK_MANIFEST_FULLDRY.json (regen --rental --cores 28
--phys-nodes 4; 225 cells; sha256 recorded in TIMING report).
THP: enabled=[always], shmem=[always] (pre-existing, verified).
T0 (dry run): 2026-12-26T23:24:43-05:00

## Phase 0 timings (measured)
- rental_preflight.sh: 0.64 s (rc=0; WARN tree-dirty = dry-run outdirs)
- rental_diag.py full: 1.69 s (STREAM parallel payload 47.23 GB/s, 28 cpus)
- make python-substrate (clean rebuild): 0.94 s, BYTE-IDENTICAL artifact
- verify_x86_blobs: VERIFY-OK x3
- stage0 builds (2 makes): 0.68 s
- competitor venv (datasets/ray/polars/duckdb): 26.61 s, imports OK
- FINDING: runbook minimum-work rule references `ceil_Bps` in
  diag.json; actual field is stream_ceiling.parallel.payload_GBps_sum.
  Literal rule on this host: clamp(5s*47.2GB/s,10GiB,25%RAM)=31GiB
  fixture — see TIMING report.

## Phase log
- [x] Phase 0 setup/preflight/diag/build/manifest/smoke
- [x] Phase 1 stage0 (23 cells) — 1495s, audit clean
- [x] Phase 2 comparative core (large/p2g + histml-comp; ray separate)
      core01 2527s, core02 7272s, comp 13432s, ray 2557s, all rc=0
- [x] Phase 2b pipe matrix (28 cells) — 2223s rc=0
- [x] Phase 3 resilience (6 unittest files + soak 300) — all green
      (mtbf EDQUOT env failure, rerun OK with TMPDIR=/dev/shm)
- [x] Phase 4 wscale (21) 1300s + qsweep (18) 1095s + repeat 317s
- [x] Phase 5 fill: medium (54 cells) — 378 rows; resumed at 2s
      cooldown per owner decision (3177s total)
- [x] Wrap: integrity audit (1127 measured, 0 failures),
      analyze_runs (§10.1-6 scored, §10.7 NOT SCORED), TIMING_REPORT.md

## Batch log
(fill per batch: outdir, cells, seed, wall, measured, failures)
- smoke1 (discard blind large): wall 273.21s rc=0 (fixture GEN + hash
  dominated; reps 1.6s each @6.5GB/s)
- smoke2 (stage0-base-lazy-n2): wall 164.66s rc=0 (~116s = fixture
  re-hash overhead at sha256 0.5GB/s)
- HASH CHANGE (owner-directed): runner switched sha256 -> xxh3_128
  (py-xxhash; xxhsum -H3 CLI fallback = xxh3_64; sha256 last resort)
  + stat-keyed sidecar fixture-hash cache (spot-check age default
  3600s, G8_FIXTURE_REHASH=1 forces). Measured: hash 0.50 -> 5.78
  GB/s; zero-rep runner startup 6.22s (was ~116-150s overhead).
  Driver1 restarted 2026-12-26 ~23:5x, stage0 resumes from banked
  rows (17). Babysitter/runbook updated (xxhash deps + §4 note).

## Integrity failures
(none yet)

## Hash audit (2026-12-26, owner-prompted look-ahead)
Switch to xxh3 (change-detection hashes):
- run_g8_benchmarks.py: fixture hashes (cached) + per-run output
  hashes + artifact/plugin hashes -> hash_file (xxh3_128). DONE.
- run_ml_bench_tier.py: corpus input_sha256 -> input_hash (xxh3_128,
  alg recorded; field had no downstream consumers). DONE.
- test_resilience_mtbf.py: already CRC32 (in-repo precedent, cites
  sha256 throttling timed consumer). No change.
Keep sha256 (provenance vs committed digests; small files anyway):
- verify_x86_blobs.bash + frun.bash embedded md5/sha256 (supply-chain
  verification against committed values — must not change).
- rental_preflight.sh substrate sha256sum (compared to rental-prep
  REPORT.md recorded digest).
- run_ml_bench_tier bench_sha256/wrapper_sha256 (source identity).
No hashing at all (byte/count compares): soak_exactness.py,
bench_ml_pipeline.py slot counts, diag pack (placement/STREAM),
analyze_runs.py. ray_mtbf.py imports hashlib unused.
Label fix: gen_manifest validation string "sha256-exact-..." ->
"content-hash-exact-..." (descriptive only; runner keys on
"self-consistent" prefix). Affects future regens only.

## Decisions / deviations
- Local manifest regenerated for dev topology (cores=28, phys=4),
  mirroring babysitter on-box regen; committed rental manifest
  (239 cells, cores=128) NOT used locally.
- large stays 10 GiB (committed size): minimum-work bump NOT applied;
  literal-rule fixture would be 31 GiB locally. Rationale + rental
  implication in TIMING_REPORT.
- No commits/pushes in this dry run (local-only evidence); outdirs
  are results-fulldry-* under the G8 dir.

## 2026-12-30/31 baseline refresh (8 MiB physical-Fallow default)

The affected multi-node baseline was refreshed at commit `f7256b25`
after Fallow integration/8 MiB default, DPL capacity fix `8071a0f4`,
and G8 protocol hardening. See `REFRESH_8M_REPORT.md` for method,
results, and deltas; old `results-fulldry-*` remain historical
pre-refresh data. New outdirs `results-refresh8m-{prod1,prod2,pipe}`
hold 169 file production cells + 42 pipe cells (1353 rows / 931
measured, 0 integrity failures; 2 cold block cells skipped).
`fulldry_cell_rates.json` now reflects fresh file-input medians (230
cell entries); `BENCHMARK_MANIFEST_FULLDRY.json` regenerated at
`f7256b25`; `BENCHMARK_MANIFEST_RENTAL.json` remains the placeholder
to regenerate on the rental box. Logs/analysis are in
`results-refresh8m-logs/`.
