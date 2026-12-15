# Rental prep 2 — Tier 0/1/2/3 (WO-NUMA-DPL-RENTAL-PREP-2)

Done while the rental waits on machine availability. No frozen files
touched (`forkrun_ring.*`, shim, substrate header unchanged); no
production behaviour changes. All new code is rental tooling plus one
synthetic-plugin fixture in the established ML plugin tree.

## What landed

**Tier 0 — first-hour diagnostic pack** (`diag/rental_diag.py`, the
single authoritative implementation; `rental_preflight.sh` delegates):
topology/SMT/DMI/hypervisor capture, kernel confounders
(`numa_balancing`, THP, governor, steal), per-filesystem
`copy_file_range`/`sendfile`/read+pwrite rung probes, placement-audit
self-test, STREAM ceiling.
- `diag/placement_audit.py` — kernel ground truth via `move_pages`
  status query (raw syscalls; `mbind` seccomp-denied here → falls back
  to affinity+first-touch with the reachable node *computed* from
  cpulists, honestly expected=0 on this fake boot where all nodes list
  all CPUs). Self-test PASS locally.
- `diag/stream_ceiling.py` — single + parallel memcpy ceiling,
  payload vs traffic labelled. Local: 7.2 GB/s single, ~114 GB/s
  28-core sum (64 MiB buffers).

**Tier 1 — locally verified scripts**
- `diag/ext_producer.py` — external-process pipe producer, exact
  sequence verified (5000 records byte-identical), rate pacing checked.
- `diag/perf_wrap.sh` — degrades to no-counters if PMU restricted;
  verified working here (IPC emitted).
- `diag/ubuntu24_smoke.sh` — **PASS**: substrate builds from scratch
  in ubuntu:24.04 and exact-smokes. Found+fixed en route: correct
  package is `bash-builtins` (+ `python3-dev`); `libbash-dev` does not
  exist on 24.04. Runbook/babysitter/preflight corrected (4+1+1 sites).
- `diag/rehearse_checkpoint.sh` — **PASS**: temp origin/clone, batch
  commit+push contract, SIGKILL mid-batch, recovery from origin only,
  4/4 batches exactly once.
- `python/benchmarks/ml/plugins/ml_plugin_synth.c` — `synth_memcpy` /
  `synth_compute` (same bytes moved, per-byte ALU differs), exact vs
  input in `mode="plugin"` locally.

**Tier 2 — manifest** (rental only; base manifest byte-identical,
regression gate held): 223 → 237 cells.
- ZC factorial completion: ml-light {aware,blind}×zc @phys w14,
  yyjson blind-zc @cores.
- 6 synth cells (dpl/blind/legacy × memcpy/compute, w=cores, reps=3).
- 5 input-placement cells: block-storage twins (warm+cold) of discard
  aware/blind @cores + yyjson block-warm. Runner support:
  `input_placement`/`cache_mode` manifest fields (emitted only when
  non-default), `FIXDIRS` with per-placement fixtures + content
  assertion, cold-cache drop before the timed region with the result
  recorded in evidence (`cache_drop: ok|failed: ...` — never silently
  warm). Mini-manifest smoke: all 4 new cell kinds rc=0, integrity ok,
  `fixture_fs_tmpfs` correctly false for block dir.

**Tier 3 — pre-registered criteria**: runbook §10, thresholds fixed
now (locality Δ<2% ⇒ scheduling-not-locality; <50% of STREAM ceiling
⇒ named headroom; block-vs-tmpfs >10% ⇒ block is headline; audit
wins over throughput inference; …). Babysitter instructed to score
as written.

## SSoT summary

- **Decisions affected:** none in production code. Rental-tooling
  decisions only: rung-probe results, placement ground truth, cache
  state — each now has exactly one implementation.
- **Authoritative implementations:** `diag/rental_diag.py` (probes,
  delegating), `diag/placement_audit.py` (placement),
  `diag/stream_ceiling.py` (ceiling), `gen_manifest.py` (cell list;
  runner generates commands from the manifest only, as before),
  `run_g8_benchmarks.py` (fixture dirs per placement, one place).
- **Consumers:** `rental_preflight.sh` (delegates, no re-implementation),
  runbook §1/§10, `OPENCODE_BABYSITTER.md` §2.4, runner plugin builder
  (synth mapping added beside the existing yyjson special case).
- **Duplication avoided:** rung probing exists once (diag), not in
  preflight + babysitter prose; `bash-builtins` package name corrected
  at all 6 sites to the one the Makefile itself names.
- **Intentional differences:** placement self-test `mbind` vs
  affinity+first-touch — genuinely different mechanisms (seccomp),
  both recorded per-node in output (`method` field).
- **Divergence resolved:** `libbash-dev` (runbook/babysitter/preflight)
  vs actual ubuntu:24.04 package `bash-builtins` — verified by running
  the container build; `bash-builtins` won everywhere.
- **Verification:** placement self-test PASS; diag --quick end-to-end
  (CFR EXDEV on tmpfs+ZFS, sendfile 4216/3653 MB/s vs read+pwrite
  3496/4661); STREAM parallel fixed unit bug caught by output sanity
  (B/s labelled GB/s → corrected, re-measured); ext_producer exact;
  perf_wrap available+parsed; rehearsal PASS; synth plugins exact×2;
  runner mini-manifest 4 cells rc=0 integrity ok; ubuntu24 smoke PASS;
  base manifest byte-identical after regen; `test_dpl_zero_copy` 5/5.
- **Residual:** cold-cache cells need write access to
  `/proc/sys/vm/drop_caches` on rental (root) — recorded honestly in
  evidence if denied. Placement audit on real NPS1/NPS4 untested
  (instrument validated only on fake-NUMA here). CFR behaviour on the
  rental filesystem unknown until diag runs there — by design.

## Addendum (same day): long validation + analysis pipeline

Rental still waiting on machine availability; the extra day went to
long-running validation (`diag/long_validation.sh`, sequential A→D,
logs in `/tmp/opencode/longval/`):

- **A dress rehearsal:** full rental manifest minus mlbench cells,
  `large`→`medium` compression (`diag/rehearse_rental.py`), production
  + Stage0 sections end-to-end. Per-cell wall times calibrate the
  T+20h budget.
- **B ubuntu:24.04 full python suite** in container
  (`UBUNTU24_SUITE=1 diag/ubuntu24_smoke.sh`).
- **C competitor smoke:** wrapper for serial/pool/executor/forkrun/hf
  + DPL at reduced records. Preflight finding: the wrapper hardcoded
  all variants, making the serial cell ~1h of rental; added
  `--variants` passthrough (bench's own flag, default unchanged) and
  scoped the serial cell to light (`ml_variants`), timeout 3600s.
  Manifest 237 cells (+2 synth SMT cells at w=2·cores = 239).
- **D exactness soak:** `diag/soak_exactness.py`, 5000 randomized
  configs (map/stream × DPL/blind/ZC/c_drain × orders), byte-exact or
  record-multiset under `order="none"`. Preflight caught two soak
  bugs before the long run (string `nodes='1'` rejected; unordered
  false failures) — both fixed, 30/30 clean preflight.

**Analysis pipeline** (`diag/analyze_runs.py` + `REPORT_SKELETON.md`):
runs.jsonl → per-cell tables + §10 criteria scored as written, with
honest NOT SCORED reasons. Pairing is by manifest metadata (not id
strings); defaults normalized (absent `input_placement` = tmpfs etc.);
legacy pairing ignores `q_bytes` (meaningless without DPL). Validated
on the historical dry-run results (surfaces their known integrity
failures correctly) and on fabricated complete tables (all criteria
pair and compute). Babysitter runs it at wrap-up (runbook §7).

Chain results are appended to this report when the stages finish;
any failure found becomes a fix + regression note, not a footnote.

### Chain results (2026-12-14, fake-NUMA i9 host)

- **A production (dress rehearsal): PASS.** 1,297 expected runs;
  1,309 rows total in dress/runs.jsonl, all rc=0, **0 integrity
  failures**. Wall 2:55:48. Calibration: the runner's default 5s
  cooldown between runs is ~1.8h of that wall at medium sizes —
  at rental `large` sizes measured time dominates and cooldown is
  noise. Slowest cells (median): `scale-bash-w4-medium-uma-w1`
  67.2s, w4/w1 legacy+dpl ~18s — the deliberate burn cells.
  Analyzer (`diag/analyze_runs.py`) scored the full dress dataset
  end-to-end (S10-1 pairs mostly within ±5% on fake NUMA, as
  expected; S10-3 rungs splice/read_pwrite only — CFR EXDEV here).
- **A Stage0: PASS after fixup.** First pass crashed rc=1 on the
  unbuilt `prefault_pipeline` binary (dress script omitted the
  build step the runbook §3 already prescribes). With binaries
  built, resume completed: 23 cells, 138 runs, 0 integrity
  failures, 0 non-zero exits.
- **B Ubuntu 24.04 suite: see B3 note below.**
- **C competitor smoke: PASS.** All six wrapper invocations rc=0
  with sane rows at 300k records, light only: serial 143,501
  rec/s, pool 960,607, executor 1,015,247, forkrun-UDF 1,483,731,
  hf_datasets 108,860, forkrun-plugin DPL (@2) 5,888,676.
- **D soak: PASS after config fix.** First run: 650/5,000 draws
  were invalid combos (blind on `@1`; stream+DPL without
  `dpl_nodes=''`), **zero exactness mismatches** in the 4,350
  valid iterations. Fixed soak mirrors the runner invocation;
  rerun: **5,000/5,000 exact, 0 fails** (756s, seed 20261214).

### B Ubuntu suite disposition (B2→B7, four reruns, each found a real cause)

Final state (B7): 1,726 tests, failures=6, errors=2, skipped=29 —
**all 8 remainder failures have exactly two environmental causes,
neither is a product or Ubuntu defect:**

1. **Packaging family (6 tests + 2 loader errors share it):**
   Ubuntu 24.04's setuptools ships no `setuptools.command.bdist_wheel`
   (python3-wheel provides `wheel.bdist_wheel` instead), and
   `setup.py` imported the shim unconditionally. **Fixed in
   `setup.py`** (try/except fallback to `wheel.bdist_wheel`, the one
   import site — SSoT). Verified: host takes the shim branch,
   ubuntu:24.04 container takes the wheel branch and
   `setup.py --name --version` runs; the 2 affected local tests pass.
   Babysitter note stands regardless: install
   `python3-{setuptools,packaging,pip,wheel}` for suite runs.
2. **`test_measurement_override_is_effective_and_documented`:**
   `F_SETPIPE_SZ` to 1MiB is denied in the rootless container
   (actual stays 65536). Pure container-namespace limit; bare-metal
   rental as root takes the full size. No action.

Provenance of the intermediate runs (each rerun earned its keep):
B2 ran the smoke instead of the suite (env var never entered the
container — fixed with `-e`); B3 captured names (failures=10,
errors=2): missing setuptools/packaging/pip + unbuilt `udf-lib`;
B4 (packages + udf-lib added) exposed a new cluster — stage0/UDF
tests failing because a stale host `_fr_udf.cpython-314` artifact
poisoned the container helper and the version barrier rightly
refused it; B5 proved the deeper copy (root `fr_udf.o` linked by
make timestamp logic) survived `.so` purge; B6 never ran (an
apostrophe in a script comment broke the container quoting — caught
by smoke-first discipline); B7 (both purge layers) = the result
above, zero barrier refusals. Net rental-relevant facts: fresh-clone
builds on ubuntu:24.04 are clean (none of the stale-artifact modes
can occur — the files are gitignored build products), the substrate
+ UDF helper build and exact-smoke there, and the suite is green
modulo the two items above.
