# G8 final report — rental benchmark readiness + fake-NUMA dry run

```text
Overall: [G8 COMPLETE WITH QUALIFICATIONS]
```

**No physical NUMA validation was performed. No rental hardware was
used. All performance numbers are fake-NUMA (`numa=fake=4`)
characterization from the existing i9 — functional/protocol evidence
only, never physical-locality claims.**

## 1. Repository identity

Start `1ba13bf3…` (G7) → end see git log (HEAD==upstream==remote
verified at close; worktree clean). `/mnt/ramdisk/forkrun` untouched
(read-only references only). Reports+results archived in-repo under
this directory (tmpfs-independent).

## 2. Commits (each pushed + verified)

5ff886a6 manifest/runner · eb56a3cf first dry-run package ·
8ee62716 10GiB bump · 7f8a89f8 Stage0 diagnostic regime ·
ca9d390b tmpfs fixtures · 660c3cfe SIZES-drift fix · 58a17663
protocol-principle timeout unwind · e58a7c99 partial progress ·
8a709f2d plugin/discard tiers · a1c99c7a THP runbook ordering +
env capture · 098f8e79 THP-tier reports · 94c3345c cleanroom DPL +
G8 cleanroom cells (+runner cooldown/freq evidence) · final
package commit (this report set: dispatch-guard fix + tests,
cleanroom results, artifact-manifest refresh).

## 3. Gate dispositions

- **G8A inventory/design: PASS.** Every benchmark inventoried;
  UMA/legacy/DPL modes source-verified; Stage0 variants enumerated
  from source at acdfa285 (incl. distributed mmap lazy+serial+
  pipeline); canonical manifest frozen (142 cells after plugin + cleanroom
  tiers).
- **G8B infrastructure: PASS.** Manifest-generated commands,
  per-run §41-schema records, sha256 integrity per run, artifact
  hashes in ARTIFACT_MANIFEST.json, runbook generated against manifest.
- **G8C dry run: PASS with recorded deviations.** Full manifest
  executed across tiers (madvise complete first dry run; THP tier
  complete for plugin/discard/Stage0/spot cells). Deviations:
  large=10GiB under memory cap (not literal ≥10 s/run for echo
  cells); Stage0 provenance is sibling-commit acdfa285 (tree absent
  at frozen commit — rental precondition); one wedged rep recorded
  (scanner commit-loop stall, see DRY_RUN_REPORT).
- **G8D rental readiness: PASS.** RENTAL_RUNBOOK.md executable as
  written; topology adaptation rules defined; THP-first ordering
  (then no-THP repeats only if time remains).

## 4. Answers (§42, distilled)

1. Existing benchmarks: BENCHMARK_INVENTORY.md.
2. Tested modes: UMA/legacy/DPL production (Bash full, Python
   locked+streaming subsets) + 10 Stage0 variants + plugin tier.
3–5. Legacy & UMA paths correct everywhere; DPL byte-exact with
   attestation evidence per cell (incl. 10GiB and wrap cells in G7).
6. Three-path comparison (fake): within ~±10% per workload at
   workers=14; discard ceilings DPL>legacy>UMA (parallel ingest).
   Cleanroom-exec (Python, workers=28, map-only timing): DPL ≈
   legacy at ceiling — light 790 vs 793, medium 937 vs 934 MB/s,
   yyjson DPL 1295 MB/s; launcher runs DPL ingest itself
   (fresh-only v1, identity map).
7. Workers: saturate ~physical cores (14); SMT ≤+12%; 1-worker NUMA
   modes ≈2.3× 1-worker UMA on W1.
8. Nodes: @2→@4 flat on fake topology (artifact, not scaling data).
9. Q: flat 256K–4M within ~10% on fake; default unchanged; note the
   DPL fixed L=4 window caveat for rental interpretation.
10–12. Stage0: all variants tested; distributed mmap works in all
   prep forms; mmap≈pwrite per prep class in diagnostic regime.
13. vs historical: diagnostic@10GiB 3.1–8.8 GB/s exceeds the
   historical table (producer-regime difference, documented);
   full-integrity ceiling ~0.5 GB/s is the consumer FNV passes.
14. Repeatable: ≤5.2% median drift (madvise repeat batch).
15. Ingest-bound: W1/discard ceilings.
16. Downstream-bound: W4 (all modes converge), Python collect cells.
17. Fake-limited: all placement/scaling/locality readings.
18. Rental commands ready: runbook + manifest + runner.
19. Unresolved for rental: true scaling efficiency, locality delta,
    Stage0 ranking under campaign feeder profiles, and the residual
    plugin-rate accounting vs the ML-bench class (session-measured
    1.3–2.4 GB/s at workers=28, not archived; G8 cleanroom cells
    measure 0.79–1.30 GB/s map-only — collect-path/corpus/thermal
    differences documented in DRY_RUN_REPORT).
20. Stop triggers: runbook §6 (integrity failure, missing attestation,
    Stage0 tree absent at rental commit, preflight failures).

## 5. Residual qualifications

1. Stage0 tree must land at the rental commit (separate WO).
2. Scanner commit-loop wedge observed once (discard-DPL cell):
   state snapshot preserved in DRY_RUN_REPORT; production fix is a
   separate WO (G8 scope forbids production changes).
3. Cleanroom DPL is v1 fresh-only: identity numa-map only, no G3
   ingest-restart supervision in the launcher (ingest death is
   fatal in-launcher → whole-job in-process fallback, with the
   at-least-once side-effect caveat that implies). Adding archived
   workers=28 in-process plugin cells beside the cleanroom cells
   remains rental work.
4. Release-check gate remains red from the G7 regression session
   (nested-suite flakes/deadline; outer suite otherwise clean).
   G8 production touches: launcher `--dpl-q` ingest wiring
   (`forkrun_cleanroom.c`) + dispatch guard (`run.py`
   `_cleanroom_dpl_servable`), pinned by new tests in
   `python/tests/test_cleanroom_numa.py`. Frozen ring files
   (`forkrun_ring.c/.h`, substrate header/stubs) untouched.

## 6. Next work order

Physical-NUMA rental execution from RENTAL_RUNBOOK.md under separate
authorization — THP tier first, no-THP repetitions only if time
remains. Precondition: land stage0/ tree at the rental commit.
