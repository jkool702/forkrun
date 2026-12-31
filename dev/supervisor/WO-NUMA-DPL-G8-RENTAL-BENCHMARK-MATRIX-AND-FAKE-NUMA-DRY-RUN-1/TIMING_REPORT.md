# FULLDRY timing report — rental dry run (2026-12-26/27)

Complete dry run of the rental sequence (`RENTAL_RUNBOOK.md` +
`OPENCODE_BABYSITTER.md`) on the dev host: i9-7940X, 28 threads,
single socket, **fake NUMA 4 nodes**, 125 GiB RAM. Start commit
`148a494275aa90ff7edcccac4636047d9ca50f98`. Local manifest regenerated
for this topology (`--rental --cores 28 --phys-nodes 4`, 225 cells,
sha256 `3c05f11c…`; timeout-patched mid-campaign to `4fd46c44…`, see
Finding 3). All results are fake-NUMA evidence — **no physical-NUMA
conclusions may be drawn from this run** (runbook §0). Per-cell
numbers: `results-fulldry-logs/ANALYZE_FULLDRY.md` (analyze_runs.py).
Final audit: **1127 measured reps, 0 integrity failures, 0 blind
attestation misses, 0 aware-placement degradations**.

## 1. Time per stage: observed vs estimated at 2 s cooldown

Observed = what this run actually took (protocol as committed when
the batch started: 5 s cooldown, sweeps at 10 s; medium resumed at
2 s per owner decision). Estimated-at-2s = observed − rows×(cd−2).

| Phase | Batch | Rows | Observed | Est. at 2 s | Work (elapsed sum) |
|---|---|---|---|---|---|
| 1 | stage0 | 138 | 24.9 min | 18.0 min | 11.4 min |
| 2 | core01 | 329 | 42.1 min | 25.7 min | 12.7 min |
| 2 | core02 | 306 | 121.2 min | 105.9 min | 81.9 min |
| 2 | comp (5+3 cells) | 34 | 223.9 min | 222.2 min | bench-internal* |
| 2 | comp-ray | 4 | 42.6 min | 42.4 min | bench-internal* |
| 2b | pipe | 172 | 37.0 min | 28.4 min | 18.5 min |
| 3 | resilience (7 items) | — | 5.4 min (+1.2 rerun) | same | — |
| 4 | wscale | 105 | 21.7 min | 7.7 min | 3.4 min |
| 4 | qsweep | 90 | 18.2 min | 6.2 min | 2.7 min |
| 4 | repeat | 42 | 5.3 min | 3.2 min | 1.7 min |
| 5 | medium | 378 | 53.0 min | 43.7 min | 30.3 min |
| **Total batches** | | **1598** | **589.9 min (9.83 h)** | **503.4 min (8.39 h)** | |

\* mlbench `elapsed_ns` is reconstructed from the bench's own
light-row timing and understates invocation wall by ~6×; batch wall
is the truth for comp/ray. Sunk costs not in the table: first comp
attempt killed at timeout after 37.8 min; diagnostic bench re-run
17.8 min; Phase 0 smokes 437.9 s (incl. one-time fixture generation).

Phase 0 (setup, each measured): preflight 0.64 s; full diag 1.69 s
(STREAM parallel payload 47.2 GB/s); clean substrate rebuild 0.94 s
(byte-identical); stage0 builds 0.68 s; competitor venv 26.6 s;
manifest regen ~2 s; smoke cells 273.2 s + 164.7 s (pre-hash-fix;
~240 s of the first was one-time fixture generation).

Phase 3 detail: headline 22 s (forkrun_clean=749, forkrun_killed=481,
processpool_clean=447 MB/s, max recovery gap 0.130 s); mtbf 206 s +
74 s rerun (see Finding 5); dpl_frontend_parity 1 s (8 tests);
numa_recovery 1 s (8); dpl_zero_copy 1 s (6); dpl_numa_blind 59 s (5);
soak300 32 s (300/300 exact).

## 2. Rental projection (10 h clock, measurement stops T+8h)

Assumes rental rep counts ≈ committed-manifest plan (core 666, pipe
172, stage0 138, wscale 145, qsweep 110, medium 378, comp ~38 rows)
and per-rep elapsed ≈ dev-host (Zen 5 per-core speedups would help
CPU-bound cells; discard cells scale with memory bandwidth — diag on
the rental box replaces these assumptions in hour 1).

| Scenario | Projected wall | Verdict |
|---|---|---|
| A. Protocol as committed (5/10 s cooldown, fixed sizes, 1800 s mlbench timeouts) | ~10.5–12 h | **Over budget.** Measurement truncates at T+8h mid-Phase-4; first-invocation mlbench timeouts burn ~30 min/outdir. |
| B. A + 2 s cooldown + mlbench timeouts 3600/7200 | ~8.5–9 h | Fits only if comp has no timeouts; Phase 4 at risk. |
| C. B + runtime-targeted sizing (§4) | ~7–7.5 h | Fits with buffer; Phase 5 fill usable as slack. |

## 3. Findings (each cost or risked rental time)

1. **Fixture re-hashing dominated runner startup.** Every invocation
   re-hashed ~54 GiB at sha256 0.5 GB/s (~116 s/batch). Fixed during
   this run (owner-directed): xxh3_128 (5.8 GB/s measured) +
   stat-keyed sidecar cache with 1 h spot-check expiry
   (`G8_HASH_SPOTCHECK_S`, `G8_FIXTURE_REHASH=1`). Startup now
   ~6 s. Same switch applied to `run_ml_bench_tier.py` corpus hashes
   (field renamed `input_hash`, alg recorded). Provenance hashes
   (embedded blob verification, preflight substrate digest, source
   `bench_sha256`) deliberately stay sha256. Babysitter/runbook
   updated (xxhash deps, §4 note).
2. **Cooldown sleeps were 39–82% of wall** in discard-class batches
   (wscale 81%, qsweep 82%, core01 65%, stage0 46%). Owner decision:
   **2 s everywhere** — runner default changed 5→2, babysitter sweep
   and soak commands 10→2 (done). Saves ~86 min in this campaign,
   ~102 min projected on the rental. Validate with an hour-1 decay
   probe (one discard cell × 5 reps at 0/1/2/5 s) before trusting
   2 s under sustained load.
3. **mlbench competitor cells cannot finish a first invocation
   inside the committed 1800 s timeout.** Corpus pregen alone took
   ~20 min (babysitter estimates ~7), plus ~18 min of trials
   (executor, warm corpora) = ~38 min > 1920 s budget → SIGKILL,
   integrity=False row, and the pregen cost is paid again per
   outdir. Prior dry runs contain zero histml rows — this path was
   never actually exercised. FULLDRY mitigation: timeouts 1800→3600
   (serial 3600→7200, matching babysitter text). Rental must do the
   same AND budget comp as hours: measured comp batch 223.9 min +
   ray 42.6 min vs babysitter's ~45 min batch guidance. Consider
   time-boxing hf/serial first under pressure (ray-last rule exists;
   add serial/hf to it). Warm-corpus invocation times measured:
   executor ~18 min, hf ~9 min, forkrun systems ~2–9 min.
4. **Three cells were orphaned by babysitter selection.**
   `histml-aware-w28`, `histml-dpl-w28`, `histml-dpl2-w28`
   (forkrun's own ML rows) matched no phase selector (ids lack
   `-p2g-` despite size_class=p2g). Babysitter `keep()` fixed to
   `histml-` prefix; cells ran here in the comp batch (all green).
5. **Phase-3 mtbf fixture prep copies ~3.8 GiB into a tempdir** and
   failed here with EDQUOT (dev-host quota); passed on rerun with
   TMPDIR=/dev/shm (73.6 s). Rental box: confirm temp space/quota
   in preflight, or point TMPDIR at the fixture tmpfs.
6. **Runbook minimum-work rule references `ceil_Bps` in diag.json;
   the field is `stream_ceiling.parallel.payload_GBps_sum`.**
   Applied literally with this host's 47.2 GB/s it demands a 31 GiB
   `large` fixture (25%-of-RAM cap on the rental ≈ 64 GiB) — the
   STREAM ceiling overstates achievable cell rates ~10×, so the
   rule as written would balloon fixtures. Fix the field name and
   reconsider the multiplier (see Finding 7 for the alternative).
7. **Fixed input sizes × wildly different rates = unpredictable
   phase budgets.** Rep times spanned 0.3–82.7 s (p50 2.7 s, p90
   16.4 s). Runtime-targeted sizing (per-cell bytes = rate × ~5 s,
   bucket-quantized, floored; anchors kept at 10 GiB) would have
   cut non-mlbench elapsed 154.8 → 103.1 min (−33%) on this campaign
   while satisfying ≥3 s/rep everywhere. Proposal ready to implement
   in gen_manifest + runner fixture keying (see babysitter §2/§4
   amendment notes); not yet implemented.
8. **No placement audit was exercised.** analyze_runs scored S10-7
   NOT SCORED (no --audit files). The babysitter mentions
   `placement_audit.py` only via the diag self-test; rental should
   run a real audit on headline DPL cells (criterion 7 + §10.1
   ground truth), budgeted ~10 min.
9. Minor: preflight "tree dirty" WARN fires on dry-run outdirs
   themselves (untracked results dirs). Rental babysitter commits
   per batch, so this is cosmetic there; here it marked Phase 0
   exit rc=0 with warnings only.

## 4. Changes made during this dry run (all in the G8 dir)

- `run_g8_benchmarks.py`: xxh3_128 hashing + sidecar fixture-hash
  cache + spot-check env knobs; `--cooldown-s` default 5→2;
  `hash_alg` recorded in env.json.
- `run_ml_bench_tier.py`: corpus hash sha256→xxh3_128 (`input_hash`).
- `gen_manifest.py`: validation label `sha256-exact-…` →
  `content-hash-exact-…` (future regens).
- `OPENCODE_BABYSITTER.md`: xxhash apt/pip deps; `histml-` selector
  fix; cooldown 10→2 (sweeps + soak) + decay-probe note.
- `RENTAL_RUNBOOK.md`: §4 hash/cache note; §5 cooldown wording.
- New artifacts: `BENCHMARK_MANIFEST_FULLDRY.json`, this report,
  `FULLDRY_STATUS.md`, `results-fulldry-{preflight,smoke,stage0,
  core01,core02,comp,comp-ray,pipe,wscale,qsweep,repeat,medium,
  logs}/` (runs.jsonl + summary.json + env.json per outdir, logs).

## 5. Sample completeness check

Every babysitter phase produced its rental artifacts: preflight.log +
diag.json; per-batch runs.jsonl/summary.json/env.json; Phase-3 logs
incl. headline numbers line; soak log; analyze_runs report scoring
§10.1–§10.6 (S10-7 NOT SCORED as designed). On fake-NUMA the §10
scores are the expected nulls (blind≈aware |Δ|<2% on most pairs;
transfer=splice on all 104 deduplicated ZC runs since CFR returns
EXDEV file→memfd here; best cell 17.6% of the STREAM payload
ceiling) — the rental re-scores the same criteria on hardware.

## 6. Addendum — external review adjudication (2026-12-27)

Four independent reviews of the results tables. Each claim checked
against the committed rental manifest, frun.bash, and raw rows.
Verdicts: **CONFIRMED** (fixed), **PARTIAL**, **REJECTED** (evidence
contradicts), **OPEN** (rental must answer).

| # | Claim | Verdict | Evidence / action |
|---|---|---|---|
| 1 | No application-plugin cells on pipe input (pipe filter requires size_class=large; ml-plugin/yyjson are p2g) | CONFIRMED (substantive) | Committed-manifest pipe selection had 8 "plugin" larges — all synth-*; zero ml-light/yyjson. Babysitter pipe selector rewritten: p2g ml-light/yyjson subset included (pipe 28→47 cells on rental manifest). |
| 2 | yyjson ZC twins + inputplace cells orphaned by id-substring selectors | CONFIRMED | Exactly 3 orphans on committed manifest (2 yyjson-zc + inputplace-yyjson); inputplace discard (large) ran only under --pipe-input where its block source is overridden (vacuous arm). Core selector now size_class-based; 0 orphans on both manifests (verified programmatically). inputplace excluded from pipe selector. |
| 3 | histml-aware/dpl/dpl2 orphaned | CONFIRMED (found in dry run) | Fixed earlier (`histml-` prefix); superseded by size_class selector. |
| 4 | No placement audit ran (S10-7 unscored) | CONFIRMED | placement_audit.py self-test now exercised locally (rc=0, JSON out). Rental must run a live-PID audit on headline DPL cells (move_pages ground truth) — budgeted Phase 0/2 item, still to add to babysitter commands explicitly. |
| 5 | DPL −14–25% on medium bash @n4 = extra 50 ms poll tick | PARTIAL (mechanism plausible, impact bounded) | Rep-level: DPL medians sit exactly one ~50 ms quantum above legacy on sub-second cells (w2: 365 vs 313 ms; w3 bimodal 363/417 vs 310/363). Quantization is real (elapsed values cluster at 50 ms steps in bash cells). At ≥3 s reps (runtime-targeted sizing) this is <2% — no pre-rental code fix (frozen campaign); watch on rental. |
| 6 | w1 NUMA "scaling" cells really run 4 workers | CONFIRMED | frun.bash:1471-1479 raises workers to node count when nodes>explicit. Data agrees: dpl-n4-w1 483 ≈ uma-w4 470; uma-w1 (true 1 worker) 130. Documented here; rental w-scaling curves must annotate effective workers. |
| 7 | Blind ~7% faster on file ZC; aware ~15% faster synth-compute | PARTIAL | Blind-ZC file +6.8% confirmed in twins. Synth-compute aware +16% did NOT reproduce in isolated rerun (aware 651 vs blind 655 MB/s) — campaign-context artifact, treat as parity. |
| 8 | "12–100×" competitor headline mixes workload types | CONFIRMED (framing) | Like-for-like: forkrun-udf 208 vs pool/executor ~110 MB/s ≈ 1.9×. C-plugin rows (1.25–1.33 GB/s) vs Python competitors conflate payload+framework. Lead with 1.9× forecourt; keep C-plugin gap as separate axis. |
| 9 | No pread_only cells | CONFIRMED → FIXED | Zero pread cells in committed manifest. Runner pread support added (bash --dpl-pread / python dpl_pread_only); 2 cells added to rental supplement; smoke-verified end-to-end here: 6,253 MB/s (plain DPL 6,613; splice-ZC 5,146), integrity OK, attested. |
| 10 | No rayfast / polars / duckdb competitor cells | CONFIRMED → FIXED | Bench supports all three systems; manifest had none. Cells added (rayfast w28; polars/duckdb w28 medium-only via ml_variants). Caveat: bench_native paths have NO test coverage — babysitter smoke gate now includes histml-comp-polars-w28 (pays pregen in hour 1). |
| 11 | No skew/asymmetric-consumer or hugetlb cells | CONFIRMED (absent by design?) | Zero such cells in committed manifest. Not added here (needs design work, not just manifest rows). Open decision for owner: skew cells are the publish-frontier stress; hugetlb remains deprioritized follow-up. |
| 12 | inputplace cold≈warm because drop failed / tmpfs? | CONFIRMED (failed) | Every cold rep recorded cache_drop="failed: Permission denied" (no sudo here) — arm vacuous in this dry run, honestly recorded. Rental: sudo drop_caches or cold cells must be labelled failed-drop in §5 audit (add cache_drop check to babysitter §5). |
| 13 | Quantized bash discard medians = artifact sharing? | REJECTED (sharing) / CONFIRMED (quantization) | Raw elapsed_ns are distinct per cell but cluster at ~50 ms steps (reactor poll quantum at teardown on ~2 s runs); n2≈n4 medians expected on fake-NUMA (same physical topology). Runtime-targeted ≥3 s reps shrink the quantum to <2%. |
| 14 | UMA w1 anomaly = NUMA pipeline overlap magic | REJECTED | Fully explained by #6 (effective workers 4 vs 1; uma-w4 470 ≈ dpl-w1 483). |
| 15 | ceil_Bps field missing | CONFIRMED → FIXED (text) | diag.json field is stream_ceiling.parallel.payload_GBps_sum. Runbook/babysitter now name it + warn literal clamp ⇒ 31–64 GiB fixtures. |
| 16 | Competitors should run last (truncate sacrifices them, not thesis) | PARTIAL | Owner priority order puts comparative Phase 2 second; within Phase 2, order comp cells ascending by expected duration (udf → polars/duckdb → pool/executor → hf → serial, ray last per existing rule) so truncation cuts the whale cells. Pregen is paid by the first mlbench invocation regardless of order (smoke gate now pays it in hour 1). Babysitter ordering note added via smoke cell (#10). |
| 17 | Add pin-only arm (affinity on, MPOL_BIND off) via EPERM shim to decompose locality vs scheduling | OPEN (feasible, recommended) | Shim exists in-tree (python/tests/test_dpl_numa_blind.py:296, LD_PRELOAD EPERM on set_mempolicy). With g_numa_blind=0 the shim yields exactly affinity-only executors + unpinned-policy consumers... consumer pinning still attempted (affinity applies, mempolicy EPERMs) — that IS the pin-only arm. Cost: 4 cells (discard + synth-compute aware/blind/pin-only). Synth-compute is the discriminating payload per #7. Recommend adding if Phase-2 budget allows after runtime-targeted sizing. |
| 18 | Stage accounting differs by ~5.5 min | EXPLAINED | Reviewer's sum included Phase 3 (5.4 min) which the batch table excludes. 589.9 + 5.4 ≈ 595.3 min ≈ their 9.92 h. No discrepancy in source data. |
| 19 | Phase-3 results missing from tables; soak depth | CONFIRMED (presentation) | Phase-3 summary appended to FULLDRY_RESULTS_TABLES.md. Rental soak: Phase 3 soak300 (32 s here) + Phase 5 thermal soak loop remain the budgeted items; a multi-hour soak is NOT in the babysitter plan — owner decision if wanted. |
| 20 | Logical sharding pairs / W scaling for rental cores | PARTIAL | gen_manifest rental already scales worker levels from --cores (128 → 28/64/128/256). @4-logical-on-NPS2 cells exist in supplement via phys_nodes=2 + n4 twins. Explicit {0,1} vs {0,0,1,1} shard-pair cells: not present as such; add only if ring-contention at high node counts becomes a rental question. |

Budget effect of fixes: pipe 28→47 cells (+~10 min), pread/rayfast/
polars/duckdb +5 cells (native cells are minutes; rayfast ~10 min),
core gains the 7 previously-orphaned cells (already counted in §2
projections where noted). Net rental projection unchanged in shape:
Scenario B ~8.5–9 h, Scenario C (runtime-targeted sizing) ~7–7.5 h.

## 7. Addendum — code-review round 2 fixes (2026-12-27, post-push review of e10ba840)

External read-only review of the pushed branch. All findings verified
in code/data; fixes applied and smoke-verified locally:

1. **P1 tier allowlist (CONFIRMED, fixed):** run_ml_bench_tier.py
   `--system` choices lacked rayfast/polars/duckdb → all three new
   cells would have died in argparse. Choices added. Smoked through
   the actual G8 runner (one outdir, shared corpora): polars median
   51.9 MB/s ok, duckdb ~29.7 MB/s ok, rayfast measured 838/856 MB/s
   ok after fix #2. (Rates are bench-reconstructed light-row MB/s.)
2. **P1 rayfast row-count bar (found by the smoke):** the bench
   skips rayfast-heavy BY DESIGN, so the cell emitted 2 rows <
   runner _min_rows=3 → integrity False despite exact output. Cell
   now scoped ml_variants="light,medium" in gen_manifest.
3. **P1 placement auditor (CONFIRMED on all three counts, fixed):**
   x86_64 mbind was 246 (kexec_load) → 237 (asm/unistd_64.h verified);
   i386 move_pages 311 → 317 (unistd_32.h verified); aarch64/riscv
   generic numbers (235/239) were already correct. audit_pid now
   samples memfd mappings first with per-class accounting; negative
   move_pages statuses are reported as page_errors, never counted as
   nodes (ok requires valid>0 and error fraction ≤50%). New
   --memfd-fd mode audits the actual memfd file via /proc/<pid>/fd
   (libc mmap + fault-in + move_pages self-query); --scan-memfd finds
   the largest live memfd for babysitter use. Self-test now reports
   mbind_ok separately (nodes 0-2 verified via real mbind here;
   node 3 denial surfaced honestly). Synthetic-writer test: MPOL_BIND
   node2 + pwrite → auditor reports 16384/16384 pages on node 2.
   Babysitter Phase 2 now mandates a live audit per batch.
4. **P1 analyzer integrity filtering (CONFIRMED, fixed):**
   cell_table medians included integrity-failed reps. Now
   decision-grade stats use integrity_status==True reps only;
   failures still counted. Regression test added:
   diag/test_analyze_runs_integrity.py (passes, incl. cold-cache
   condition filter: failed drops excluded from cold stats).
5. **P2 condition validity (CONFIRMED, fixed):** runner records
   evidence.cache_drop_ok; analyzer excludes failed-drop cold reps
   from throughput stats (legacy rows via cache_drop string);
   babysitter §5 audit prints COLD-DROP FAILED count.
6. **P1/P2 budget honesty (CONFIRMED, fixed by implementation):**
   runtime-targeted sizing now EXISTS in gen_manifest
   (--runtime-target --rates fulldry_cell_rates.json --rate-scale;
   bucket grid 64MiB..10GiB log-nearest, 256MiB floor multi-node,
   live-set ~60 GiB warning printed). Committed rental manifest is
   targeted@rate-scale 1.0; babysitter regen computes the scale from
   diag STREAM payload (rental/47.23). Smoke-verified: plugin-light
   rep 5.7-5.9 s at t4g (target 5 s), integrity OK. Scenario C is now
   demonstrated machinery, not a proposal. Also fixed: mlbench
   corpus tmpdir is per-outdir, so the smoke gate did NOT prepay
   Phase-2 pregen — runner now honors G8_MLBENCH_TMPDIR (babysitter
   sets it; smoke4 verified corpus reuse).
7. **Effective workers (CONFIRMED, fixed):** records now carry
   workers_requested + workers_effective (bash rule from frun.bash
   worker reconciliation; derived, labelled as such).
8. **Stale docs (CONFIRMED, fixed):** stage0 tree present (subtree
   SHA 5e0579c… identical to acdfa285, verified) — runbook §0/§3
   corrected; single-socket scope limit stated explicitly in §1b
   (intra-socket domains only; NPS1 has no locality comparison);
   stale counts fixed (244 cells; pipe 47).
9. **REJECTED:** synth-compute aware/blind +16% — isolated rerun
   gives parity (651 vs 655 MB/s). UMA-w1 anomaly — fully explained
   by effective-workers (item 7). Quantized discard medians —
   distinct raw values, ~50 ms reactor-tick quantization on ~2 s
   runs, not artifact sharing. 5.5 min accounting delta — Phase 3
   inclusion difference, explained.
10. **OPEN (owner decisions, unchanged):** skew/asymmetric-consumer
    and hugetlb cells (absent from manifest by design gap, need
    design work); pin-only arm (EPERM shim exists at
    test_dpl_numa_blind.py:296; recommended 4-cell addition);
    multi-hour soak beyond Phase-3 soak300 + Phase-5 thermal loop;
    no-THP tier (Phase-5 conditional, still not exercised).

## 8. Addendum — round-3 additions (owner-directed, 2026-12-28)

1. **Pin-only arm implemented + smoke-verified.** LD_PRELOAD EPERM
   shim (diag/mempolicy_eperm_shim.c, pattern from
   test_dpl_numa_blind.py) denying set_mempolicy only; runner builds
   it per outdir and injects LD_PRELOAD for pin_only cells (bash +
   python paths). Cells: discard-pylocked-…-dpl-pinonly + synth
   memcpy/compute pinonly twins (placement="pinonly", exempt from
   aware/blind audit checks by construction). Smoke (discard pinonly
   w28): integrity OK, 6,637 MB/s, affinity_ok=1 / mempolicy_ok=0 on
   all 4 executors, placement_degraded=true — exactly the
   affinity-only signature. Decomposition on rental:
   locality = aware − pinonly, scheduling = pinonly − blind.
2. **Multi-hour soak protocol implemented + exercised.**
   diag/soak_loop.sh (parameterized duration/cells, per-iteration
   outdir+seed, 2 s cooldown, 30 s inter-iteration gap); babysitter
   Phase 5.3 rewritten around it (headline trio, checkpoint every
   ~6 iterations, fill until T+7.5h). Local exercise: 5 iterations ×
   discard cell, all integrity OK, cpu_freq_khz evidence present.
   (Exercise caught+fixed a missing-parent-dir redirect bug.)
3. **No-THP tier hardened; local flip denied (recorded).** Babysitter
   Phase 5.2 now specifies exact headline pairs, pre/post sysfs
   verification reads, env.json cross-check (a batch whose env.json
   still says always is invalid), trap-guarded restore, and
   skip-don't-fake on permission denial. Local attempt
   2026-12-28T00:37-05:00: `sudo tee` → password required (sysfs
   root-owned) — tier is protocol-ready, first real execution is on
   the rental. env.json THP capture verified present in existing
   outdirs ([always] both knobs here).

## 9. Addendum — code-review round 4 fixes (2026-12-28, post-push review of a6d3800c)

All findings verified against code/manifests; fixes applied and
exercised locally:

1. **P1 selector/manifest incompatibility (CONFIRMED, fixed):**
   runtime-targeted t* size classes broke size_class-keyed
   babysitter selectors (core matched only 14 histml cells, pipe 0
   → runner treated empty --cells as UNFILTERED and would have run
   all 224 production cells on pipe input). Fix is structural:
   gen_manifest stamps phase-core/phase-pipe/phase-medium tags from
   PRE-targeting metadata; babysitter selects on tags only. Runner
   now fails CLOSED on an explicit --cells selecting nothing (early
   check before fixture generation + late check retained).
   Regression test diag/test_selectors.py regenerates fixed and
   targeted manifests and asserts identical selector counts
   (core 119, pipe 50, medium 54, 0 orphans on 247-cell rental
   manifest) plus runner fail-closed on empty/unmatched selections.
   Default-manifest byte-identical gate re-verified.
2. **P2 native polars/duckdb association (CONFIRMED, fixed):**
   _variant_of() returned None for polars-native/duckdb-native →
   no corpus association, no timing override, wall-time fallback.
   Native rows now map to medium explicitly; notes carry
   out=kept/expected-kept; bench_native asserts exact kept count
   against a filter-only native count (duration>=100 AND known
   event; kept=4997892 at 5M, NOT 5M — an equality-to-n_records
   assert was smoke-caught as wrong). Re-smoke through runner:
   polars trial 1.2 s / 4.05M rec/s, duckdb 7.6 s / 0.65M rec/s,
   bench-internal boundaries, integrity OK, xxh3 corpus hashes.
3. **P2 pregen wiring (CONFIRMED, fixed):** babysitter §2.3 now
   exports G8_MLBENCH_TMPDIR and explicitly pre-generates all three
   corpora there; §3 smoke and Phase-2 guidance + tmux `-e` note
   updated; timing text corrected (smoke no longer claimed to
   prepay by itself).
4. **P2 auditor identification/classification (CONFIRMED, fixed +
   live-tested):** scan-memfd now identifies the engine input memfd
   by name — forkrun_input (bash) or forkrun_ingress (python
   substrate, discovered live) — identified inputs qualify at
   >=64MiB regardless of the fallback size threshold; unidentified
   largest-memfd audits report ok=false. Page errors classified:
   ENOENT/EFAULT (holes) acceptable and accounted; any other errno
   fails the audit (unexpected_page_errors). analyze_runs S10-7 now
   preserves ok/mode/valid/error-fraction/identity fields.
   LIVE TEST on an actively running Python DPL map (10 GiB fixture,
   slow payload, hole-punching active): scan identified
   /memfd:forkrun_ingress, 121,760 valid pages across nodes 0-3,
   96 ENOENT holes, 0 unexpected errors, ok=true.
5. **P2 soak exit/hard-stop (CONFIRMED, fixed + exercised):**
   failures counted, loop continues per soak policy, exits NONZERO
   if any iteration failed; absolute STOP_AT_EPOCH support;
   iterations not started when remaining time <= last iteration
   duration; sleep capped to remaining. Exercised with failing
   cells: exit=1, failures=2 counted.
6. **Pin-only contrasts (added):** analyze_runs S10-1b scores
   locality = aware − pinonly and scheduling = pinonly − blind per
   trio; verified on synthetic trio.
7. **Stale counts:** runbook 244 → 247 cells (247 after pin-only
   additions); babysitter pipe count 47 → 50 (tag-based count on
   the committed manifest).

## 10. Addendum — code-review round 5 fixes (2026-12-28, review of a3ebd031)

1. **P1 soak hard-stop command (CONFIRMED, fixed fail-closed):**
   babysitter prescribed `date -d 'T+7.5h'` (invalid GNU date →
   empty STOP_AT_EPOCH → silently degraded to DURATION_MIN=9999).
   Babysitter now computes STOP_AT_EPOCH=$((T0_EPOCH + 7*3600 +
   30*60)) from the recorded rental-start epoch (T0_EPOCH export
   added at §1 step 4, re-derivable from STATUS.md ISO T0), with a
   guard that aborts if unset. soak_loop.sh validates a SET
   STOP_AT_EPOCH fail-closed: empty/non-numeric/past values exit 2
   with instructions (exercised: all three cases). DURATION_MIN
   numeric-validated too.
2. **P2 soak integrity propagation (CONFIRMED, fixed + exercised):**
   runner exits 0 on integrity-failed reps; soak counted only
   runner rc. Loop now inspects each iteration's runs.jsonl and
   counts measured reps with integrity_status != true (missing/
   unreadable records count as failure; non-numeric inspection
   output normalized to failure). Exercised against a fake runner
   exiting 0 while writing an integrity-failed measured rep:
   integrity_fails=1 detected per iteration, loop exits 1.
   Valid STOP_AT_EPOCH=+8s with DURATION_MIN=9999 honored exactly.
3. **P2 selector test underassertion (CONFIRMED, fixed):**
   diag/test_selectors.py now asserts EXACT counts (core 119,
   pipe 50, medium 54 on the 128c/2-node generation) and ID-set
   equality between fixed-size and runtime-targeted manifests per
   phase, plus pipe ⊆ core. Passes on the committed generator.
4. Stale count: runbook rental-manifest count verified at 247 cells
   (the 244 → 247 correction itself landed in round 4).

## 11. Addendum — code-review round 6 fixes (2026-12-28, review of 588819cb)

Both residual soak edge cases confirmed and fixed:

1. **Strict execution deadline (CONFIRMED, fixed):** the loop gated
   only iteration STARTS; the first iteration (no duration estimate)
   and any iteration outliving its predecessor could overrun the
   deadline unboundedly. Every runner invocation is now wrapped in
   `timeout -k 15s <remaining>s` (TERM at deadline, KILL after 15s
   grace — inside the 30-min margin before T+8h); a deadline-killed
   iteration (rc=124) counts as failed; the scheduling gate remains
   so the timeout rarely fires in steady state. Header/babysitter
   text now states the residual caveat honestly: timeout signals
   the runner, a spawned cell subprocess may briefly outlive it —
   the existing orphan-PID audit runs after soak exit. Exercised:
   STOP_AT_EPOCH=+8s, DURATION_MIN=9999, sleeping fake runner
   killed at exactly 8s (rc=124), loop stopped, exit 1.
2. **Coverage-validating inspection (CONFIRMED, fixed):** an empty
   or warmup-only runs.jsonl previously yielded integrity_fails=0.
   Inspection now computes expected measured reps from the manifest
   for CELLS and fails on integrity failures PLUS missing reps
   (expected==0 or unreadable manifest/records fail closed).
   Exercised with a mode-controlled fake runner (real manifest):
   empty records → integrity_fails=5 (all expected reps missing),
   exit 1; full clean records → integrity_fails=0, exit 0.

## 12. Addendum — gap-closure re-runs (2026-12-28, owner query)

Coverage audit of the post-round-4 selections against dry-run
records found 11 phase-core and 26 phase-pipe cells never exercised
in the original campaign (pinonly/pread/yyjson-ZC/inputplace-yyjson
core cells; the application-plugin pipe subset). Closed locally:

1. **PREAD-on-pipe tagging bug (found by the audit, fixed):**
   phase-pipe tagging included pread_only cells, but DPL rejects
   pread-v1 on pipe input at entry — those two pipe cells could
   only fail. gen_manifest now excludes pread_only from phase-pipe
   (pipe 50 → 48; test_selectors exact pins updated, passing).
2. **Core gaps run** (results-fulldry-gapclose, 34 measured, all
   integrity OK): synth pinonly twins 669/670 MB/s (≈ aware 671;
   blind campaign 571 was the round-4 artifact, isolated rerun
   parity), discard pinonly 6,382 MB/s, discard pread 6,610 MB/s
   (≈ plain DPL 6,613), yyjson zc 1,264 / blind-zc 1,271 / pread
   1,294 MB/s, inputplace yyjson block-warm (file) 960 MB/s.
3. **Pipe application-plugin subset run** (results-fulldry-pipe2,
   24 cells, 116 measured, all OK): pipe now covers ml-light and
   yyjson application payloads on all four modes (bash yyjson DPL
   pipe 1,600 MB/s vs file 1,613 — pipe parity for parse-bound
   work; discard pinonly pipe 3,614 MB/s).
4. **Targeted-bucket subset run** (results-fulldry-targeted):
   rep medians t256m 5.3s, t1g 3.8s, t2g 6.9s, t4g 5.5s, t10g 1.9s
   (cap-bound discard) — bucket sizing lands in the 2–10 s band.
5. **Cooldown A/B:** discard cell at 2 s cooldown median 6,493 MB/s
   vs 6,613 @5s (core01), 6,296 @5s (repeat), 6,356 @10s (wscale) —
   inside run-to-run spread; no decay signal on this cell/host.
   (Rental hour-1 decay probe remains the Zen-5 check.)
6. **Real-cell soak exercise** through the round-6 loop
   (discard cell, 2 min): 2 iterations, coverage inspection clean,
   exit 0; scheduling gate stopped before an overrun iteration.
7. **Runner resume robustness (found by EDQUOT during gapclose):**
   a quota-truncated runs.jsonl tail crashed done-set resume.
   Loader now skips malformed lines, truncates the corrupt tail,
   and warns (exercised on the actual truncated file); analyzer
   loader likewise tolerant.
8. Exact babysitter §2.3 pregen command validated (rc=0, no-op
   against existing corpora).
Campaign totals after gap closure: 1,307 measured reps, 0
integrity failures. Remaining unexercised-by-design items are
unchanged: no-THP tier (sudo-denied locally), multi-hour soak
duration itself, skew/hugetlb cells (not in manifest).

## 13. Addendum — code-review round 8 fixes (2026-12-28, review of 23a7f567)

1. **P1 JSONL recovery could destroy valid records (CONFIRMED,
   fixed + regression-tested):** the round-7 loader summed valid
   line lengths and truncated there; with mid-file corruption the
   truncate cut into a valid trailing record while the in-memory
   done-set still counted it complete. Rewritten as
   _load_runs_summary(): tracks actual byte offsets, truncates at
   the first bad offset only for EOF-suffix corruption, atomically
   rewrites (tmp+fsync+replace) with exactly the valid records for
   mid-file corruption, and newline-separates a valid unterminated
   final line before appends. diag/test_runs_recovery.py pins all
   four cases (tail, mid-file, no-newline, clean). Analyzer loader
   likewise tolerant (warn-and-skip).
2. **P2 soak coverage was aggregate-only (CONFIRMED, fixed):**
   inspection now validates the requested ID set against the
   manifest (unknown/misspelled IDs fail closed with -1) and
   compares actual vs expected (benchmark_id, repetition)
   identities — missing and duplicate reps count as failures.
   Exercised: bogus ID in CELLS → per-iteration failure, exit 1;
   exact clean coverage → exit 0. Also: with an absolute
   STOP_AT_EPOCH requested, missing timeout(1) now fails closed at
   preflight (previously degraded to scheduling-only).
3. **Analyzer completeness (fixed):** cells whose valid measured
   count n != manifest reps are marked INCOMPLETE in the table,
   listed in a Completeness section, and excluded from ALL S10
   scoring (medians map is complete-only). Verified on synthetic
   incomplete pairs. Full-campaign re-analysis is unaffected
   (all dry-run cells complete).

## 14. Addendum — code-review round 9 fixes (2026-12-28, review of c04516fb)

Both remaining completeness gaps confirmed and closed:

1. **Soak coverage now true set equality:** unexpected measured
   identities (set(actual) − expected) count as failures alongside
   missing, duplicates, and integrity failures. Exercised with a
   fake runner emitting one extra unrequested cell record on top of
   complete clean coverage: integrity_fails=1 per iteration, exit 1.
2. **Analyzer identity-based completeness:** _identity_complete()
   requires valid measured repetition identities == {1..reps} with
   no duplicates (count equality alone passed [1,2,3,4,4] for
   reps=5); when a manifest is supplied, unmanifested result IDs
   are excluded from scoring entirely (including S10-2 best-cell).
   Table rows carry the same INCOMPLETE tag. Regression cases added
   to diag/test_analyze_runs_integrity.py: duplicate-plus-missing
   pair is not scored; a 20 GB/s unmanifested ghost cell does not
   become best cell over a complete 1 GB/s manifest cell. Both pass.

## 15. Addendum — AWS C7a spot adaptation (2026-12-29, owner-directed)

Rental target changed to **AWS C7a.metal-48xl spot** (dual-socket
EPYC 9R14 Zen 4, 192c/192t, per-minute billing, preemptible with
~2 min warning). Protocol adapted (babysitter + runbook rewritten
for spot; no engine changes):

1. **Node-count spot test (Phase 0.5):** `--spot-test` manifest —
   discard + yyjson × {legacy, DPL, DPL-ZC} × {@2,@4,@8}, w=192,
   reps=3, runtime-targeted. Per-mode selection rule (discard
   primary, 2% tie → smaller, yyjson disagreement noted), then
   final regen with `--dpl-nodes`/`--legacy-nodes`. gen_manifest
   post-pass rewrite verified (192c regen: dpl all at chosen count,
   0 duplicate ids; default manifest byte-identical gate intact).
   **Measured engine limitation (new):** DPL with logical nodes >
   physical nodes fails integrity (all workers die) on BOTH
   frontends (reproduced: python @8-over-4 any workers/order;
   bash frun @8 rc=1 abort; legacy @8-over-4 passes; DPL @4-over-4
   passes). Spot selection now disqualifies integrity-failing
   counts per mode; @8 failing at physical==8 or all-counts-fail
   is a stop-and-escalate engine issue. If rental physical is 8,
   @8 identity mapping is expected to work (dry-run @4-over-4 did).
2. **Waste minimization:** runner cooldown default 2s → 1s
   (discard-ceiling batches pass --cooldown-s 2); runtime-targeted
   buckets extended (t20g/t40g; normalized rate lookup across
   node/worker counts); live-set guard (regen prints GiB; >40% RAM
   → --target-s 2.5). Targeted subset verified 3.8–6.9 s reps.
   Planning estimate at 192 threads (targeted ~5 s + 1 s cooldown):
   forkrun core+pipe ≈ 2 h, stage0 ≈ 0.5 h, resilience minutes,
   competitors owner-boxed (serial/hf long tail droppable first),
   sweeps ≈ 1–1.5 h. Order-of-magnitude only — diag STREAM +
   hour-1 smokes recalibrate.
3. **Checkpoint daemon (`diag/spot_checkpoint.sh`):** commits+pushes
   STATUS.md + outdir evidence every ≤5 min (runner flushes per rep;
   tmp/ never staged), polls IMDSv2 spot termination every 30 s,
   final-pushes on notice (bounded 90 s) and writes PREEMPTED.txt.
   Babysitter §6 rewritten around it + manual pushes at breaks;
   §8 recovery covers both session death and fresh-instance
   relaunch (clone at STATUS Current SHA, done-sets resume, corpora
   regen ~20 min unless on persistent EBS).
4. **Priority tiers replace the 10 h clock:** P0 setup+spot test →
   P1 stage0 → P2 comparative core+pipe → P3 resilience →
   P4 competitors (droppable, batched last) → P5 sweeps → P6
   owner-gated fill (medium/no-THP/soak). Owner may stop after any
   tier; soak stop anchored to T0_EPOCH remains available for the
   optional soak. Babysitter execution order matches.

## 16. Addendum — WO1 overcommit fix + WO2 rental-safety hardening (2026-12-29)

1. **WO1 (`8071a0f4`) — DPL logical-shard overcommit fixed.** The
   §15 limitation "DPL logical nodes > physical fails integrity" was
   root-caused to one terminal out-of-range claim allocation per
   executor overflowing the reorder-buffer capacity
   (`ceil(total/Q)+4`); `fr_dist_capacity_compute` now adds
   `num_executors` slack (plus a TSan-visible atomic publish counter
   fix). Regression suite `python/tests/test_dpl_overcommit.py`
   (14 tests: mapping, Python+Bash @8-over-4, sparse/legacy controls)
   passes normal/ASan/TSan; embedded x86 Bash blobs rebuilt. Old
   "overcommit always fails" notes in runbook/babysitter are
   superseded; any current integrity failure at L>P is a regression
   to escalate, not an expected limitation.
2. **WO2 — resource/env guards (shared `resource_guard.py`):**
   * Fixture live set must fit **40% of available memory** (min of
     `/proc/meminfo` MemAvailable and cgroup limit-current) for both
     `gen_manifest` (rental/spot) and selected cells in
     `run_g8_benchmarks`; over-budget is a hard refusal with suggested
     `--target-s`, no silent resize. Runner now generates only
     selected cells' fixtures (previously all manifest combos).
   * Runner preflight checks scratch free bytes/inodes/quota, block
     fixture dir storage, FD budget (Python authoritative estimator
     `python/forkrun/_fdguard.py` reused), and THP expected/effective
     (`--thp-expected`/`G8_THP_EXPECTED`, both enabled+shmem must
     match; refusal occurs before outdir/fixture work). Write failures
     (EDQUOT/ENOSPC/EMFILE) abort with explicit path+resource
     diagnostics.
   * `env.json` now captures full environment (memory+cgroup, THP
     effective/writable, mempolicy probe, allowed CPU/mem lists,
     rlimits, backing fs/free/inodes/quota, preflight budgets,
     optional `G8_MLBENCH_TMPDIR` stats).
   * `diag/rental_diag.py`/`rental_preflight.sh` expose the same
     probes (incl. mempolicy go/no-go, fd w192/w384 budget, scratch,
     THP writability).
3. **FRONTENDS FD guard:** Python (`_api.py` -> `_fdguard.py`) and
   Bash (`frun.bash`, preserving caller soft/hard limits across the
   cleanroom soft-raise) refuse before worker creation when
   `open_fds + 6*workers + 8*nodes + 64` exceeds RLIMIT_NOFILE,
   distinguishing soft vs hard insuffiency and never auto-raising.
   New `python/tests/test_fd_limit_guard.py` (8 tests) covers decision,
   Python and Bash frontends with no payload side effects on refusal.
4. **Protocol/data safety:** ML pregen now validates marker+exact line
   count and atomically repairs/refuses partial corpora
   (`run_ml_bench_tier.py`; ML block generation is temp+replace).
   `analyze_runs.py` excludes aware DPL rows whose attestation has
   `mempolicy_ok=0`/`placement_degraded=true` (pin-only exempt) and
   lists them under "Placement condition exclusions". Timeout evidence
   now includes descendant `/proc` snapshot + stderr tail; cleanup
   still exact-PID only. New `diag/run_protocol_tests.sh` wrapper runs
   selectors, JSONL recovery, analyzer integrity, and resource-guard
   tests (4/4 pass); protocol-machinery rule added to runbook and
   babysitter. Cleanroom DPL remains fresh-only (no restart-attach;
   existing envelope tests pin resume refusal).
5. **Docs:** runbook/babysitter updated for preflight go/no-go,
   first-hour probes, 40% budget/fd/THP gates, CFR-vs-pipe-ZC labels,
   50 ms poll quantization / <2 s canaries, cleanroom fresh-only,
   timeout diagnostics, `mempolicy_ok=0` exclusion, optional
   persistent-EBS `G8_MLBENCH_TMPDIR`, and WO1 commit status.

## 17. Addendum — WO3 review-correction pass (2026-12-29)

External review of WO2 identified two rental blockers and several
smaller issues; all closed in the focused follow-up:

1. **mempolicy probe nodemask/allowed-node fix (`resource_guard.py`).**
   Probe now parses online + `has_memory` (or per-node meminfo) +
   `Mems_allowed_list`, selects a deterministic node from their
   intersection, and builds a dynamically sized unsigned-long nodemask
   (`maxnode` = whole allocated words, node N needs maxnode>=N+2 per
   kernel get_nodes decrement). Tests cover sparse node lists, allowed
   restrictions, multi-word masks (nodes 64/130), fake-sysfs no-allowed
   node, and real-probe result shape.
2. **Analyzer placement validation is now fail-closed.** Aware DPL rows
   require a valid `dpl_report` with `placement_degraded` explicitly
   false, consistent declared counts, harness expected executors
   (`selected_nodes`, else `global_nodes`), and complete matching
   `nodes[]` entries with `started=1`, `affinity_ok=1`,
   `mempolicy_ok=1`. Missing/malformed/truncated/degraded attestation
   and node-id mismatches are excluded from medians/S10 and listed with
   reasons; pin-only/blind remain exempt. Manifest cells with zero
   measured rows are now enumerated in the Completeness section.
3. **Timeout cleanup is process-identity-safe.** Descendant snapshots
   carry `starttime` (and correct `threads` index), process identities
   are pinned with `pidfd_open` + starttime verification, signals use
   `pidfd_send_signal` (fallback to starttime-verified kill only when
   pidfd unavailable), and bare `/proc/pid` existence no longer gates
   kills. Regression tests cover lingering-descendant cleanup and
   starttime-mismatch refusal.
4. **Cgroup effective memory walks ancestors.** `_cgroup_candidates`
   now enumerates the process cgroup and every ancestor to the v2/v1
   mount root (path from `/proc/self/cgroup`, mount from `/proc/mounts`)
   and chooses the tightest remaining `limit-current` constraint;
   `available_memory_bytes` reports all constraints.
5. **ML corpus storage preflight.** `check_ml_corpus_disk` enforces
   free bytes/inodes/quota for the shared `G8_MLBENCH_TMPDIR` (or
   `outdir/tmp/mlbench`) against conservative 5M-record estimates for
   the requested variants (existing file bytes credited), before batch
   output/fixture work; runner env records the preflight. Unit tests +
   runner refusal integration test.
6. **Small fixes:** THP writable requires both `enabled` and
   `shmem_enabled` writable (individual flags recorded); `_fdguard`
   docstring arithmetic corrected (~1,280+open @ w192, ~2,432+open @
   w384, 8 nodes); `g8-protocol.yml` also runs on feature-branch pushes.

## 18. Addendum — WO4 quota disposition + schema/fallback qualifications (2026-12-29)

External review accepted WO3 with one P2 qualification (quota was
reported but not enforced) and two small hardening notes:

1. **Quota disposition made explicit:** `_space_report` now records
   `quota_enforced=false`, `quota_policy="advisory_best_effort_only"`,
   and a `quota_note` explaining the hard gates are statvfs bytes/inodes
   while actual write `EDQUOT` aborts via the IO diagnostic path. Runbook
   and babysitter state this explicitly; regression test covers an
   abundant filesystem with a restrictive reported quota (preflight
   passes, advisory fields recorded) and a low-space filesystem (still
   refuses) so quota is never silently treated as a hard gate.
2. **Analyzer schema keys mandatory:** aware DPL reports must now
   include `mode`, `num_nodes`, and `executor_count` (not merely match
   them when present), matching the current C report producer; tests
   cover missing mode/num_nodes/executor_count.
3. **Pidfd fallback qualified:** docstrings/docs state preferred
   `pidfd_send_signal` is process-identity-safe; the starttime +
   `os.kill` fallback used only when pidfd is unavailable is verified
   best-effort with a tiny non-atomic check/kill race acknowledged.

## 19. Addendum — 8 MiB physical-Fallow baseline refresh (2026-12-30/31)

After the Fallow coalescing integration and the physical-Fallow default
change to 8 MiB (`f7256b25`), the affected multi-node baseline was
re-measured on the i9 fake-NUMA host:
- 169 of 171 multi-node production cells (all DPL + legacy, Bash +
  Python, file input; 2 cold block cells skipped — no cache-drop
  permission) + 42-cell pipe subset; THP always, cooldown 1s,
  `FORKRUN_FALLOW_QUANTUM` unset (8 MiB default).
- 1353 rows / 931 measured reps, 0 integrity/exit failures, all
  cells complete; 0 placement/attestation exclusions. Wall ~2h39m
  detached driver (plus a resumed 10-min initial shell timeout).
- DPL discard cells improved ~+10–25% (e.g. Python DPL discard n4/w14
  6.44→7.69 GB/s, Bash 5.19→6.43); plugin ~parity (−1% median);
  legacy ~parity (−0.8% median); cleanroom −2..−6% (observed);
  pipe subset +1.9% DPL / +3.9% legacy median. Full n4/w28 set
  re-measured (e.g. wscale discard DPL n4/w28 6.23→7.29 GB/s).
- `fulldry_cell_rates.json` updated (169 file medians; 8 previously
  missing cells added → 230 cell rates; file-only recomputation);
  `BENCHMARK_MANIFEST_FULLDRY.json` regenerated at `f7256b25`.
  `BENCHMARK_MANIFEST_RENTAL.json` remains the pre-rental placeholder
  (regenerate on the 384 GiB rental box; refreshed-rates preview live
  set ~130.3 GiB vs 70.3 GiB old, exceeding the dev-host 40% budget).
- New artifacts: `results-refresh8m-{prod1,prod2,pipe}/`,
  `results-refresh8m-logs/`, `REFRESH_8M_REPORT.md`; old
  `results-fulldry-*` retained unchanged as historical baseline.
- Resilience smoke at current HEAD: headline 1/1, mtbf 3/3, DPL
  frontend parity 8/8, NUMA recovery 8/8, DPL ZC 6/6, DPL blind 5/5,
  soak300 300/300 exact; protocol tests recorded in refresh logs.

## 20. Addendum — Phase 1b perf flamegraph profiles + fixture prefetch (2026-12-31)

Added a scheduled Phase 1b item (after Phase 1 Stage0, before Phase 2)
to the rental runbook/babysitter for real big-NUMA CPU profiles:
- `diag/perf_flamegraph.py` profiles 4 representative 192-worker
  manifest cells (DPL discard aware, DPL discard blind, legacy discard,
  DPL yyjson aware) x3 reps with the Fallow WO pipeline:
  `perf record -F 99 -e cycles --call-graph dwarf,16384 --inherit` ->
  `perf script` -> `stackcollapse-perf.pl` -> `flamegraph.pl`, plus
  per-rep `perf report --stdio`. Selected by manifest attributes so
  chosen node counts/Q stay authoritative; DPL attestation checked via
  `analyze_runs._aware_attestation_invalid_reason`.
- Two-stage pipeline: `--stage record` runs first and alone (clean
  samples); `--stage fold` then runs concurrently with the new untimed
  `diag/pregenerate_fixtures.py --tags phase-core,phase-pipe` fixture
  prefetch for Phase 2/2b. Both finish before Phase 2 starts. Compact
  artifacts: `results-rental-perf/summary.json`, `env.json`, aggregate
  SVGs, `.folded.gz`, per-rep reports/meta/logs; raw `perf.data` stays
  under `tmp/` and is removed by fold (never committed).
- Setup: babysitter apt installs `linux-tools` for the kernel and
  clones pinned FlameGraph `/opt/FlameGraph` @ `41fee1f9`; preflight
  probes `perf --version`/FlameGraph/paranoid. Script auto-prefers
  `sudo -n` only when paranoid > 1 and available; if PMU blocked,
  record `SKIPPED — PERF UNAVAILABLE` and continue; no fake profiles.
- `spot_checkpoint.sh` now stages compact profile artifacts (SVGs,
  folded.gz, report txt, meta.json; never tmp/). Protocol wrapper gains
  `diag/test_perf_flamegraph.py` (preset selection + fake-perf fold
  pipeline + pregen selection), now 5/5.
- Dev-host sanity (i9 fake-NUMA4, 28-worker manifest, 1 rep each):
  4/4 workloads valid, 4 aggregate SVGs produced, ~16 s capture +
  ~25 s fold (plus ~14 s first-run plugin compile); well under the
  <1 h budget; 3 reps expected comfortably <1 h on the rental.
