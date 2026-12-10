# G7 — Overall regression report

## Suites (final state at HEAD 318bd087 + test hardening)

| Suite | Result |
|---|---|
| DPL standalone core (incl. G7A over-claim checks) | PASS |
| Ledger / fake-publisher | PASS |
| Comprehensive §L (crash frun + G6 frun env) | 69/69 PASS (LB7/LC/LG/LH/LM/LN/LO…) |
| Comprehensive FULL | **280/280 PASS** |
| `test_frun.sh` | **100/100 PASS** (rerun post-G7C sync) |
| Python focused (parity 8, death-contract 9, ABI 5, abort 7, helper-death 17, recovery 8, reactor 31, scanner-death 7, source-setup 4, fork-stdio 1, reproducible 4, IDL 10) | PASS |
| Python G6+G7B gated cells (with test lib) | PASS (locked/stream/queue/wrap) |
| **Full Python suite** (1720 tests) | see below |

## Full Python suite runs (all logs preserved in this directory)

| Run | Wall | Outer result | Notes |
|---|---|---|---|
| full (run1) | wedged ~65 min, killed | — | fork-child stdio deadlock (below); consecutive cascade via `_RUN_LOCK` |
| full2 | 777 s | FAILED failures=1 skipped=26 | outer: release_check only. Nested: parity×2 timing, IDL×2, reproducible |
| full3 | 864 s | FAILED failures=2 skipped=26 | outer: second_death (timing) + release_check. Nested: IDL, parity |
| full4 | 687 s | FAILED failures=1 skipped=26 | outer: release_check only (nested first_death timing) |
| full5 (final) | 2745 s | FAILED failures=1 skipped=26 | outer: release_check only. Nested: 2400 s deadline INCOMPLETE, no test failures recorded |

### Failure classification (per WO §5 taxonomy)

1. **Fork-child stdio deadlock (run1 wedge) — production defect, FIXED
   (`fc69b0c6`).** Worker forked from a threaded process inherited a
   buffered-stdout lock held by another thread; first `_flush()`
   deadlocked forever (live stacks: child in
   `_io__Buffered_flush → PyThread_acquire_lock`; reactor thread in
   select; main + later tests blocked on `_RUN_LOCK`). Fix: fresh
   stdio wrappers in `fork_child` child branch + regression test.
   Suite completions in runs 2–5 are the proof (previously impossible).
2. **IDL schema gap — pre-existing baseline, FIXED (`3e9fb86d`).**
   `ring_numa_ingest_distributed_pwrite_lazy` never entered
   `tools/idl_schema.py` SCHEMA (since the builtin landed pre-G1);
   `tools/test_idl.py` failed standalone. Added entry + regenerated
   artifacts (+12 lines); IDL failures absent from full4/full5.
3. **Reproducible-build stale object — build defect, FIXED
   (`e620a75f`).** `Makefile.substrate` missed
   `distributed_pwrite_lazy.c` prerequisite; stale shim object
   survived DPL-only edits. Nested gate caught it via touch-forced
   rebuild mismatch. Deps fixed; standalone reproducible suite passes.
4. **Recovery-test kill-timing races — test-harness defect, HARDENED
   (`2ee9cc85`, `318bd087`).** G4 recovery tests killed the ingest
   child at pidfile sight, occasionally before launch attestation
   landed (production correctly refuses restart then — fail-closed).
   Flaked in nested/loaded contexts (first/second death, abort-in-
   flight ProcessLookup). Tests now poll `fr_py_dpl_launch` until
   token==1 before stopping the child; assertions unchanged.
   Standalone recovery suite 5/5 after hardening.
5. **Nested-suite deadline (full5) — UNRESOLVED, single occurrence.**
   Release-check's nested suite exceeded its 2400 s deadline with no
   recorded test failures; an orphaned nested process was found in
   `test_helper_death_excuse` materialized-stream path at
   `_numa_fork_pipeline` (nanosleep sample, single thread, children
   gone), killed by exact PID. Standalone helper-death suite passes
   (17/17, multiple runs). Mechanism undiagnosed; does not reproduce
   standalone. Outer suite itself was otherwise clean.
6. **test_release_check_passes — baseline gate, still red** solely via
   (4)/(5) nested outcomes. Its other checklist items (version, docs,
   canary, substrate, IDL after fix) pass. Pre-existing since G4/G5
   (documented failures=2 baseline then; mechanisms differ per run).

Skipped=26 throughout: environment-gated tests (multi-node NUMA
requirements on this fake topology, G6/G7 test-lib-gated cells without
`FORKRUN_G6_TEST_LIB`, etc.) — consistent with G4/G5 baselines.

## Artifact separation re-verification (final)

- `ring_loadables/verify_x86_blobs.bash`: VERIFY-OK ×3.
- Rebuilt Python substrate: 0 observer/crashpoint strings.
- Embedded payloads decode == libs (x86), hook-free.
- Protected files untouched by G7 except the justified G7A predicate
  fix in `distributed_pwrite_lazy.c` (not in the protected list) and
  the fork-child stdio fix in `python/forkrun/_childreg.py`.
