# WO-NUMA-DPL-RENTAL-PREP-1 — execution report

Plan: `/home/anthony/.opencode/plan/WO-NUMA-DPL-RENTAL-PREP-1.md`
(executed in build mode from `812fdec2`).

## A. CI dispatch validation

Dispatched on the branch via `workflow_dispatch` (no YAML changes
needed — all three Ubuntu-relevant workflows already define it):

| Workflow | Run | Result |
|---|---|---|
| idl-check | 49138652406 | ✅ success |
| shim-check | 49138649964 | ✅ success |
| bash-suite | 49138645120 | ❌ 1 failure (see below) |
| bashcompat-smoke | 49138647446 | ❌ glibc-floor + version-smoke (see below) |
| python-v0 (python-check) | 49138642511 | ❌ DPL tests (see below) |
| python-v0 (diagnostic rerun) | 49140774080 | in progress at commit time |

Findings:

1. **python-v0: every DPL test fails in the GH Docker container**
   with `NUMA ingest failed (status 1)` — frontend parity (5
   errors), wedge soak, cleanroom DPL (2), recovery (2), blind
   Bash, and the nested release gate cascading. Legacy NUMA
   tests pass. Reproduced *not* under podman (same Fedora 44
   image, in-container build, tests pass 8/8) — GH Docker
   runtime difference. Root-cause hunt: `fr_dist_setup_node`
   failures were silent; commit `325e356d` adds step+errno
   diagnostics to every setup failure path and the rerun
   (49140774080) captures the exact failing step from CI logs.
   **Root cause (diagnostic rerun 49140774080):**
   `step=set_mempolicy errno=1 (Operation not permitted)` on
   every executor — Docker's default seccomp profile denies
   `set_mempolicy` (podman's OCI profile allows it; affinity
   steps pass in both). **Fix:** EPERM-only degradation in
   `fr_dist_setup_node` — affinity still enforced, memory-policy
   enforcement skipped with a loud stderr log and honest
   `mempolicy_ok=0` in the report; all other errnos remain
   fail-closed. Regression test
   `test_mempolicy_eperm_degrades_not_fails` (LD_PRELOAD shim)
   passes locally; canonical loadables rebuilt with the fix
   (manylinux, FRESH-OK ×4, VERIFY-OK ×3). Re-dispatch pending
   at commit time. Product note: this was a genuine user-facing
   defect — DPL failed hard with no diagnostic inside Docker,
   the most common container runtime.
2. **bashcompat-smoke `glibc-floor` job fails**: shipped x86
   loadables require GLIBC_2.38 > 2.28 floor. **Pre-existing**
   dev state (symbol diff vs pre-Track-3 libs is empty;
   `__isoc23_*` appeared with the G7C local rebuilds).
   **Fixed in this prep**: x86 loadables rebuilt in
   `manylinux_2_28_x86_64` (workflow flags, FRESH-OK ×4 incl.
   native), max GLIBC_2.28, `check_glibc_versions.py` green,
   embedded blobs re-verified (VERIFY-OK ×3).
3. **bashcompat version-smoke (4.4/5.0/5.1 on ubuntu:22.04)
   fails** after building bash from source — consistent with
   the same glibc issue (dev blobs need 2.38 > 22.04's 2.35).
   The manylinux rebuild above is the candidate fix; verify by
   re-dispatch after this commit lands.
4. **bash-suite: 1 failure** — `Byte + realtime (-b 10 -u)`
   stdout token-set mismatch (unordered). Timing-sensitive
   realtime path; local `test_frun.sh` is 100/100 on this host
   (twice). No changed code touches realtime byte mode
   (Track 3 frun.bash edits are DPL-gated). Classify as flake
   pending one re-dispatch; if it reproduces, bisect against
   `812fdec2` parentage.
5. `sanitizer-validation` fails on every commit of this branch
   (pre-existing since long before this WO; tsan preflight).
   Unchanged disposition: not a blocker for rental prep.

## B. Manifest parametrization + rental supplement

- `gen_manifest.py --rental --cores N --phys-nodes P` emits
  `BENCHMARK_MANIFEST_RENTAL.json` = base 148 cells + 63 rental
  cells = **211 cells** (2×64c NPS1 defaults). Default
  generation is **byte-identical** to the committed manifest
  (verified: empty git diff) — the regression gate.
- Supplement contents: @2 twins (discard/plugin aware+blind),
  worker scaling w ∈ {28, 32, 64, 128} (64-core rental shape) (discard + yyjson ×
  legacy/blind/aware @2, @4 spots at w=cores), paired blind/
  aware Q sweep 256K–16M (@2 primary, @4 extremes),
  `histml-dpl2-w28`, competitor cells (below).
- `source_commit` in the rental manifest is the generating
  HEAD (auto-detected).

## C/D. Competitor tier + wrapper generalization

`run_ml_bench_tier.py --system {serial,pool,executor,
hf_datasets,ray,forkrun,forkrun-plugin}` + `--dpl-nodes`;
row filtering by CSV `mode` column (names are non-uniform:
hf records as `hf-datasets-*`). Runner `mlbench` branch passes
system + dpl-nodes, integrity = rc0 + row count + ≥99% out-count
where the bench reports it; headline = light e2e row generalized
across systems.

Smoke results at 200k records, w28 (this host, fake-NUMA;
wall includes bench framework-detection imports ~60–90 s):

| System | Rows | Light rec/s | Notes |
|---|---:|---:|---|
| serial | 3 | 142,262 | heavy 6,625 rec/s → ~75 min/invocation at 5M; cell reps=1, timeout 7200 |
| pool | 9 | 899,933 | e2e/prepart/lazy triples |
| executor | 9 | 974,629 | same |
| forkrun (UDF) | 3 | 1,270,389 | |
| hf_datasets | 3 | 105,831 | row-filter bug found+fixed by this smoke |
| ray | 3 | 32,489 | import ok (2.58.0); startup-dominated |

All systems produce integrity-valid rows (out-counts match the
bench’s own exactness assertions where present).

## E. Preflight + substrate strategy

`rental_preflight.sh` (G8 dir): identity/topology/THP/toolchain/
substrate-strategy/tmpfs/remote-probe audit, exit 1 only on hard
FAIL. Decision tree printed by the script and in the runbook §3:
native build → apt headers → shipped prebuilt → Fedora container.

Shipped-prebuilt artifacts (built on this host; transfer/hash
record — rental fallback b):
- `libforkrun_python.so` sha256 `3e44a3fb…` (manylinux_2_28 build
  at final HEAD: includes EPERM degradation + 256-token drain bound)
- `_forkrun_cleanroom` sha256 `4b8e01f8…`
- x86 loadables (manylinux): v2 `2e021b29…`, v3 `28b429e9…`,
  v4 `41075a59…` (also committed in `forkrun-libs/`)

## F/G. Runbook

`RENTAL_RUNBOOK.md` updated: scripted preflight (§1), NPS1/NPS4
topology branches with `@2`/`@4` dual-count protocol (§1b),
Ubuntu substrate decision tree (§3), 24 h clock budget with
phase order incl. sweeps + competitors (§5), mlbench evidence
checklist (§8), opencode babysitting procedure (§9: tmux
supervision, per-phase push checkpoints, resume-safe breaks,
T+20 h measurement hard stop).

## Addendum — zero-copy ingest variant (added post-WO, pre-rental)

Regular-file DPL chunks can transfer via `copy_file_range`
(ladder: CFR → double-splice file→pipe→memfd → pread/pwrite,
mirroring `ring_copy_main` rung structure with ENOSPC fallow-sleep
retries and zero-progress rung refusal latching). Executors use
explicit offsets and transfer fully in parallel (no `input_turn`
serialization). **Pipe inputs take a separate serialized path**
(turn-held double-splice through the executor’s pipe — the only
splice arrangement that cannot hit the multi-process splice
contention the project measured early in development; the
regular-file splice rung is likewise mutex-serialized per call).
Opt-in only: Python `dpl_zero_copy=True`, Bash
`--dpl-zero-copy`, cleanroom `--dpl-zc` (all require DPL mode);
orthogonal to placement (blind+zc valid). Attestation: report
`zero_copy` / `transfer` (`copy_file_range`|`splice`|`read_pwrite`)
/ `zc_fallbacks` / `zc_pipe_chunks` fields make the rung actually
used observable per input type.

Fake-host A/B (discard ceiling, 10 GiB tmpfs, w28, interleaved,
medians of 5): aware read+pwrite **5986 MB/s** vs zero-copy
**4851 MB/s**. **Correction from strace (post-addendum):**
`copy_file_range` tmpfs→memfd returns `EXDEV` on the first call
(1 call in the whole trace) and latches off — every “zc” file
measurement above actually exercised the *serialized
double-splice* rung, not CFR. (Report counters now attest the
serving rung per chunk: `transfer`, `zc_cfr_chunks`,
`zc_splice_chunks`.) The file-input zc penalty is therefore a
double-splice cost, consistent with early-project experience
that concurrent splicing from one source is kernel-expensive;
the rung is mutex-serialized per call for exactly that reason.
**Pipe input flips the sign:** paired interleaved discard over
an `os.pipe` producer (256 MiB, w14): read path median
**779 MB/s** vs turn-held splice path **911 MB/s (+17%, wins
3/3 pairs)**, attested `transfer=splice` in both Python and
Bash. Rental zc cells (4 added: discard aware/blind @2 w14,
discard aware @2 w=cores, yyjson aware @2 w=cores; 215-cell
rental manifest) measure whether these flip on
EPYC/Ubuntu-24.04. Tests: `test_dpl_zero_copy.py` 5/5
(exactness matrix, report attestation, blind+zc, pipe splice,
validation); blind/wedge/recovery/parity/cleanroom/shim-ABI
suites green after the change. Expected value is robustness
data (does the ladder degrade gracefully everywhere), not a
promised speedup.

Additional dry-run measurements (same host, post-ladder-final):
runner paired discard @2/w14 (wall): aware 6277, aware+zc 5109
(−19%), blind 6318, blind+zc 5387 (−15%) MB/s — placement ≈ free,
CFR penalty consistent. YYJSON plugin paired w28 (map timing):
aware 2516 vs zc 2490 MB/s (−1%, parse-bound hides CFR cost).
Histml DPL+zc single invocation (5M, w28, cached corpus):
light 1231 / medium 1351 / heavy 1358 / yyjson 2525 MB/s vs
archived DPL cell 1253 / 1418 / 1434 / 2593. Wedge-cell zc soak:
40/40 clean at ~2.1 s/rep (vs ~1.7 s aware).

**Pipe-input matrix** (`run_pipe_dzc_matrix.py`, 1 GiB pipe-fed
discard, interleaved, all attested; raw records in
`results-pipe-dzc/`): with the default 64 KiB pipe, splice won
small/mixed (previous +17% at 256 MiB shrank to −5…+10% at
1 GiB). With the pipe enlarged to 1 MiB (`F_SETPIPE_SZ`, as
production already does), splice wins 7 of 8 pairings:
@2w14 aware +8%…−8% split, @2w28 +8/+4%, @4w14 +6/+9%,
@4w28 +6/+6% (read 1014–1556 vs splice 1072–1450 MB/s across
the matrix). Pipe rates remain producer/pipe-capacity bound,
far below file-input discard — the rental pipe cells (Phase 6
fill) measure this shape on EPYC.

## Remaining

- (none for prep) Final confirmation dispatch **49155867459:
  completed success — every job green** (python-v0, build-wheel,
  all udf-acceptance and version-matrix jobs), confirming the
  `-pthread` link fix and the 256-token drain bound in CI.
  Rental manifest regenerated for the actual rental shape
  (2× EPYC 7543, 64 cores, NPS1): `--cores 64` → worker levels
  {28, 32, 64, 128}, still 211 cells.

## CI disposition (final, post-fix dispatches)

- **bashcompat-smoke**: ✅ success on rerun (49141282987) after
  the manylinux rebuild — glibc-floor job and the ubuntu:22.04
  version-smoke jobs (4.4/5.0/5.1) all green. The dev-lib
  GLIBC_2.38 floor was the single cause of both.
- **bash-suite**: ✅ success on rerun (49141285599). The single
  `Byte + realtime (-b 10 -u)` failure in run 49138645120 did
  not reproduce — classified flake (timing-sensitive unordered
  token-set check; local suite 100/100 twice).
- **python-v0**: ✅ success (49147873735) after the EPERM fix —
  all DPL tests pass inside the GH Docker container; the one
  intervening failure (`test_registry_slots_…`, cleanroom
  recovery rc=4 on first kill, only inside the nested release
  suite) did not recur on re-dispatch and passes 5/5 under a
  local 4-CPU constraint: classified load flake in the nested
  suite, not a regression (no changed code touches that path;
  it also passed in the outer suite of the same run).
  Follow-up hardening if it recurs on main: sync kills to the
  worker WAITING registration instead of wall-clock timing.
- **build-wheel / udf-acceptance matrix**: ❌→fixed. Link
  failure `undefined reference to pthread_create` building the
  substrate under `--no-undefined` against the manylinux_2_28
  sysroot (DPL executor threads; main is green only because
  main has no DPL code). Fix: `-pthread` in `ALLOWED_DEPS`
  (`Makefile.substrate`). Verified: manylinux container build
  + canary both pass with the fix. Final confirmation dispatch
  at this commit.
- **sanitizer-validation**: ❌ chronic on every branch commit
  (pre-existing, tsan preflight). Unchanged, unrelated to this
  prep; noted for the merge decision.
- **Post-zero-copy confirmation** (dispatches on `ecb1c829`):
  python-v0 ✅, build-wheel ✅, bashcompat ✅, shim ✅,
  embed build ✅; bash-suite ✅ on rerun (the `-b 20 -u -j 2`
  realtime mismatch failed twice then passed — load-sensitive
  flake class, local suite 100/100 ×3; main also green).
  One udf-acceptance job (cp311) failed on a CPython download
  SSL error — infrastructure flake, unrelated.
- Re-dispatch bashcompat-smoke + bash-suite after the manylinux
  rebuild commit; confirm glibc-floor + version-smoke mended
  and the single bash-suite failure is a flake.
- The rental execution itself: separate authorization.
