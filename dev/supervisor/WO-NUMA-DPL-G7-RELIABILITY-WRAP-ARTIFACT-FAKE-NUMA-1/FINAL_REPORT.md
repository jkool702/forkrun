# WO-NUMA-DPL-G7 — Final report

```text
Overall: [G7 COMPLETE WITH QUALIFICATIONS]
```

## 1. Repository identity

Start: `f274b49f…` (G6) on
`WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`, clean,
G1–G6 ancestors verified. End: `318bd087…` + report-archive commit
(see §2), HEAD == upstream == remote verified by `ls-remote`, clean
tree. `/mnt/ramdisk/forkrun` untouched throughout.

## 2. Commits (each pushed + verified before moving on)

| Commit | Gate | Subject |
|---|---|---|
| 1460985a | G7A | failure-time diagnostics + soak runner |
| eea68209 | G7A | fix(dpl): admit restoring publish under scanner over-claim |
| 145dc1af | G7B | production metadata-ring wrap-around recovery tests |
| abfd7573 | G7C | synchronize x86 loadables, fix embed updater staging |
| 74d2ae01 | G7D | fake-NUMA qualification matrix |
| fc69b0c6 | §5 | refresh stdio buffers in forked children |
| e620a75f | G7C | track distributed_pwrite_lazy.c in substrate deps |
| 3e9fb86d | G7C | add missing DPL ingest loadable to IDL schema |
| 2ee9cc85 | §5 | synchronize recovery-test kills to attestation (superseded) |
| 318bd087 | §5 | synchronize recovery kills on launch attestation |
| (reports) | — | archive G6/G7 reports into dev/supervisor/ (tmpfs safety) |

## 3. Sub-gate dispositions

- **G7A [CLOSED — DPL DEFECT]**: G6 Q1 hang reproduced under load with
  new diagnostics; mechanism proven from trace (`h=742 t=743 Qn=-1`
  loop): scanner over-claim + DPL `Qn<0` fail-closed deny deadlock.
  Fix aligns predicate with ordinary ingest gate. Idle soak 100/100,
  saturated post-fix soak 100/100. See G7A_Q1_REPORT.md.
- **G7B [PASS]**: 12000 majors, ≥2 traversals, slot-reuse triples
  3808/3808, F-window episode, kill-at-verified-frontier recovery —
  Bash stock, Python locked, Python streaming, byte-exact, EOF=1.
- **G7C [PASS]**: x86 artifacts rebuilt with CI flags (double-build
  fresh), libs+embedded synchronized and decode-verified, symbol
  superset, hook-free; updater symlink/stat corruption fixed;
  workflow trigger gap (missing `distributed_pwrite_lazy.c`) fixed.
  Other-arch libs remain CI-owned (glibc-2.28 containers) — stale on
  this branch until the embed job runs on merge; embedded map carries
  no other-arch keys (pre-existing). See G7C report.
- **G7D [PASS — FAKE NUMA]**: 23/23 production matrix on this
  `numa=fake=4` i9 (fresh/restart/noncontiguous/abort-only/ownership/
  @4 combined pressure). No physical-NUMA claims anywhere.

## 4. Production vs test-only evidence

Production-artifact evidence: G7C smokes (Bash fresh+restart, Python
parity on rebuilt substrate, ordinary path), G7D matrix (production
frun/substrate), full regressions. Test-build evidence (labelled):
G6/G7A/G7B controller cells + ownership traces (observer/interlocks
only in `-DFR_DIST_TEST_CRASHPOINTS` builds; production builds verified
string-free). The G7A predicate fix and fork-child stdio fix are
production-code changes justified by reproduced defects, with
regression coverage.

## 5. Test counts (final)

Comprehensive full 280/280; test_frun.sh 100/100; standalone trio PASS;
Python full suite 1720 tests: final run failures=1 (release_check
gate only; nested deadline/flake mechanisms classified in
REGRESSION_REPORT.md), skipped=26 (environment-gated). Focused Python
suites all pass standalone after hardening.

## 6. Artifact inventory (summary)

Runtime: embedded b64 (x86 v2/v3/v4+native, synced) for Bash;
substrate .so (generated, ignored) for Python. Distribution inputs:
forkrun-libs x86 synced locally; other arches CI-rebuilt on merge
(trigger now includes the DPL file). Freshness: verify_x86_blobs.bash
+ CI double-build/verify gates. See G7C report.

## 7. Fake-NUMA environment & limitations

i9-7940X, kernel 7.1.10-200.numa_emu, `numa=fake=4`, 4 nodes × all
28 CPUs, uniform distance 10, ~32 GiB/node memory partitions. CPU
affinity is trivially all-CPU; memory policy binds allocation
partitions; no remote-latency modelling. **No physical NUMA
validation was performed or claimed at any point in G7.**

## 8. Residual qualifications

1. Release-check gate red via nested-suite flakes/deadline
   (REGRESSION_REPORT §5 items 5–6): one undiagnosed nested orphan in
   helper-death stream path (single occurrence, standalone passes).
2. Other-arch embedded/libs sync pending CI embed job on merge.
3. Wrap-around evidence rests partly on test-build traces (labelled);
   production-artifact 12000-claim fresh runs are in the G7D matrix.
4. Carried G5 items: cleanroom DPL unsupported (documented exclusion).

## 9. Next work order (recommended)

Physical-NUMA validation **only** under a separate authorization once
hardware is rented. Before that, optionally: chase the nested-suite
deadline orphan with the G7A diagnostics pattern. No further
software-level DPL qualification gaps are known after G7.
