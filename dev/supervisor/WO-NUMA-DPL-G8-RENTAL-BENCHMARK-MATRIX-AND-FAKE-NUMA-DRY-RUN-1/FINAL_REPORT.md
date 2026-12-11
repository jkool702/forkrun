# G8 final report — rental benchmark readiness + fake-NUMA dry run

```text
Overall: [G8 COMPLETE WITH QUALIFICATIONS]
```

**No physical NUMA validation was performed. No rental hardware was
used. All performance numbers below are fake-NUMA (`numa=fake=4`)
characterization from the existing i9 — functional/protocol evidence
only, never physical-locality claims.**

## Answers (§42)

1. **Benchmarks that exist:** inventoried in BENCHMARK_INVENTORY.md
   (bench_harness/core, ml pipeline, NUMA-5M, epyc headline grid,
   Stage0 incumbent suite, cleanroom benches, streaming/throughput
   suites, legacy/obsolete grids excluded with reasons).
2. **Modes actually tested:** production UMA, legacy NUMA, DPL
   (Bash all + Python locked subset + Python streaming subset);
   Stage0 baseline 4 + distributed 6 variants (from acdfa285 tree).
3. **Legacy NUMA path:** works correctly on all cells (byte-exact,
   rc0); source-verified ordinary `ring_numa_ingest` selection
   (no DPL env/dispatch), topology recorded per cell.
4. **UMA path:** unchanged control, correct on all cells
   (`--nodes=1` explicit; bare frun would auto-detect fake NUMA).
5. **DPL byte-exact:** yes — every measured run sha256-verified
   (89 production cells × 7 runs, zero integrity failures);
   `DPL_LAUNCH_V1` path evidence per cell (Bash report / Python
   pidfile), Q recorded from attestation/report.
6. **Three-path comparison:** within ±10% per workload on fake
   topology (DRY_RUN_REPORT tables) — no advantage claimed/refuted;
   startup/dispatch dominates at these sizes on a 1-socket box.
7. **Worker count:** saturates ~14 (physical cores); 28 (SMT) ≤+7%;
   1-worker NUMA modes beat 1-worker UMA on W1 (scanner/indexer
   topology), converging by 14.
8. **Node count:** @2→@4 flat on fake topology (expected artifact);
   N1-legacy is not a distinct path. Scaling efficiency on real
   hardware remains the rental's question.
9. **Q:** 256K–4M flat within ~10% on fake topology; default 2MiB
   unchanged; no selection made.
10. **Stage0 variants tested:** all 10 (4 baseline + 6 distributed).
11. **Distributed mmap:** lazy, serial-prefault, and pipelined-
    prefault forms all exist at acdfa285 and all ran valid
    (465–493 MB/s dry-run regime). At the frozen G8 commit the
    Stage0 tree is **absent** — landing it is a rental precondition.
12. **pwrite vs mmap (Stage0):** statistically indistinguishable in
    this regime (443–493 MB/s cluster); prefault forms ≈ lazy.
13. **Vs historical anchors:** not comparable (different producer
    regime: direct file-stdin vs campaign feeder schedules);
    no regression claimed either way (STAGE0_RESULTS.md).
14. **Repeatable:** representative repeat batch medians within
    ≤5.2% (most ≤2%); schemas/checksums stable; runner resume-safe.
15. **Ingest-bound:** W1 (echo) — modes separate only there.
16. **Downstream-bound:** W4 (CPU payload) — all modes converge to
    payload rate; W2/W3 intermediate.
17. **Fake-NUMA-limited measurements:** everything placement/
    scaling-related (node scaling, locality, bandwidth) — see
    DESIGN §semantics; functional correctness and protocol repeatability
    are *not* limited and are proven.
18. **Rental commands ready:** BENCHMARK_MANIFEST.json (109 cells) +
    run_g8_benchmarks.py (generates all commands) + RENTAL_RUNBOOK.md.
19. **Unresolved rental questions:** true node-scaling efficiency;
    DPL-vs-legacy advantage under real remote-memory costs;
    Stage0 variant ranking under campaign producer schedules;
    Q sensitivity under physical backpressure.
20. **Stop/change triggers:** any integrity failure, attestation
    absence on a DPL cell, Stage0 tree still absent at rental commit,
    <2 online nodes, or load/memory preflight failures (runbook §6).

## Mode classification (§51)

- Production forkrun benchmarked: UMA, legacy NUMA, DPL (Bash +
  Python locked/streaming subsets).
- Stage0-only benchmarked: 10 variants (acdfa285 tree, labelled).
- Implemented but not tested: dist_ingest policy variants beyond the
  two bench binaries (LOCAL/RELATIVE/CENTRALIZED_INGEST).
- Not implemented at G8 commit: `stage0/` tree itself (exists at
  acdfa285 on sibling branch) — rental precondition, separate WO.
- Unsupported: N1-as-legacy (routes flat branch); DPL with 1 node.
- Not applicable: cleanroom DPL (no such path, G5 §14).

## Gates

- G8A inventory/design: PASS (manifest frozen, variants enumerated,
  distributed mmap accounted both forms).
- G8B infrastructure: PASS (one schema, sha256 integrity per run,
  artifact hashes recorded, runbook generated from manifest).
- G8C dry run: PASS with recorded deviations (large-size 10 s target
  scaled to 4 GiB under memory cap; Stage0 provenance acdfa285).
- G8D rental readiness: PASS (runbook executable as written modulo
  topology adaptation step §2 of the runbook).

## Commits

`5ff886a6` manifest+runner · final package commit (this report set).
HEAD == upstream == remote verified at close; worktree clean.
Results JSONL/summaries committed under `results-*/` in this
directory (tmpfs-independent evidence).
