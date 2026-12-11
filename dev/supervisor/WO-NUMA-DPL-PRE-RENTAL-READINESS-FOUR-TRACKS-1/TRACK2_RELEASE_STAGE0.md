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

(Sibling commit `acdfa28581866ee0d4e231d8141d9530e10df949`, tree
present in the local object store. Import, provenance hashes, and
build/smoke verification recorded below at landing.)
