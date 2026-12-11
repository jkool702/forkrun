# Track 2 — Release gate (2A) and Stage0 landing (2B)

## 2A. Authoritative release-check status

**Disposition: [PASS]** — the gate is green; the G8 report's
"remains red" note was stale.

Intended invocation (`python/release_check.py` docstring), run from
the repo root on the clean committed tree at `ad9ed00d`:

```
$ python3 python/release_check.py
EXIT=0
  [PASS] Tests: full suite passes
  [PASS] Docs: CHANGELOG v3.6.2 heading is final (no (unreleased))
  [PASS] Tree: no uncommitted changes
  [PASS] Engine: frozen files untouched (tree + history)
  ...
ALL CHECKS PASSED — ready to tag v3.6.2
```

Complete output preserved in `release-check-t2a.log` (this
directory). The nested suite runs fresh (subprocess
`unittest discover`, anti-recursion guard
`FORKRUN_UNDER_RELEASE_CHECK=1` skips only the gate-within-gate
test); no cache is involved.

Discrepancy resolution, point by point:

- G8 FINAL_REPORT §5.4 ("release-check gate remains red from the G7
  regression session (nested-suite flakes/deadline)") described the
  state at G8 writing time. Since then the changelog heading was
  finalized (`## v3.6.2 — 2026-11-05`, dated — the F6.2
  designed-red-until-tag guard passes), and the nested suite is
  green, including the Track 1 claim-drain fix landed before this
  run. There is no remaining failure to classify: not a product
  defect, not a timing flake, not a dirty-tree artifact.
- The G8 closeout's "`test_release_check_passes` passed after
  committing" was correct at the test layer (the test pins the
  designed-red changelog state pre-finalization and full green
  post-finalization); the final report text was simply not updated
  for the heading finalization. Both statements are consistent
  once dated.
- Two checks SKIP by design (not failures): tag-freedom
  (requires `FORKRUN_RELEASE_CHECK_TAGS=1`) and the six-wheel
  release bundle (requires `FORKRUN_RELEASE_BUNDLE`). Neither is
  part of pre-rental readiness.

No gate weakening was needed or made. Gate: **[PASS]**.

## 2B. Stage0 tree landing

**Disposition: [PASS]**

- Import: `git checkout acdfa285 -- stage0/` — the complete tree
  (127 files, ~3.0 MiB) from
  `acdfa28581866ee0d4e231d8141d9530e10df949`
  (WO-NUMA-PREFAULT-FAA-SHARED-MEMFD-ARCHITECTURE-CONFORMANCE-1).
  Verified byte-for-byte: `git diff --cached <acdfa285> -- stage0/`
  is **empty**; stage0 tree hash at source
  `5e0579c197a959ae810457f36aae63a55a575aeb`; spot hash
  `dist_ingest.c` sha256 `fc7535d4…99dd326` identical both sides.
  No sibling-branch changes outside `stage0/` imported; no
  refactoring of the protected ingest sources.
- Tracked generated binaries (`distributed_faa`,
  `distributed_faa-asan-lsan`, `distributed_faa-tsan`, ~890 KiB —
  removed at sibling tip `48eb8a67`) are retained byte-for-byte for
  exact-tree fidelity. They are regenerable artifacts; the build
  below supersedes them and the G8 runner builds/executes from
  source paths.
- Build dependencies: **none outside `stage0/`**. Three Makefiles
  (`dist_ingest`, `prefault_pipeline`, `distributed_faa`) build
  `libdist_ingest.so`, `prefault_pipeline`, and `distributed_faa`
  from in-tree sources only (libc/pthreads; no libnuma).
  Verified by building all three in a `/tmp` copy of the imported
  tree (clean builds, warnings only).
- Runner integration: `run_g8_benchmarks.py` default
  `STAGE0_SRC` now resolves to the in-repo `stage0/` (env
  `G8_STAGE0_SRC` still overrides; legacy `/tmp` extracted tree is
  last-resort fallback). Verified: default resolves to
  `<repo>/stage0`, exists.
- Smoke execution through the G8 runner against the built tree
  (5 cells × 5 measured, all integrity-valid, archived in
  `t2b-smoke/`): base-lazy-n2 4119 MB/s, dist-pwrite-lazy-n4 7922,
  dist-mmap-lazy-n4 7832, dist-mmap-serial-n2 3310,
  dist-mmap-pipeline-n2 5725 — consistent with the G8 THP tier
  medians for the same cells (4166 / 8234 / 7828 / 3319 / 5776).
  All records carry `stage0_source_commit=acdfa285…`.

Gate: tree present at this branch ✓, provenance + hashes recorded
✓, all required variant families build and execute ✓, G8
definitions unchanged ✓ (manifest untouched; runner default only).

## Track 2 overall

**[PASS]** — 2A authoritative green gate; 2B Stage0 landed and
verified. The rental precondition from G8 ("land stage0/ at the
rental commit") is satisfied for any future commit descending
from this one.
