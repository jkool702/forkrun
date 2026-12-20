# Dress rerun delta (Dec 18 vs Dec 14 baseline, 2026-12-19)

Same host/rig/seed/manifest-transform. Production + Stage0 both rc=0.
**Integrity failures: 0 in both runs** (1,309 vs 1,317 rows).
Overall median delta **−1.0%** (p10 −8.1%, p90 +10.7%, n=206 cells) —
inside sequential-rerun noise by this repo's own rules (no
interleaving possible across days). 36 cells flag |Δ|>10% with
disjoint MAD bands; grouped causes below. The bimodality mechanism
is resolved separately (`BIMODALITY_ANALYSIS.md`, shim EOF drain,
fixed after this rerun completed — so this delta still contains
the artifact; post-fix short cells should tighten).

## Groups

1. **Bimodal median flips (artifact, explained).**
   `discard-…-dpl-zc-n4-w14` +137.8%: reps [1589,3527,1591,3583,1572]
   → [3784,1679,1626,3851,3791] — same two modes, median landed on
   the other cluster. Root cause found post-rerun (shim consumed
   EOF evfd token; siblings paid 100ms quanta). Expect this cell
   family to stabilize post-fix.
2. **Fixture relocation (artifact, by construction).**
   inputplace block cells +45…+72%: fixtures regenerated in a new
   directory after quota cleanup (`g8-block-test2` vs
   `g8-block-test`, both ZFS non-tmpfs); cache/extent state differs.
   Cold arm still not actually cold (drop_caches denied, recorded).
3. **Stage0 mmap/madvise variants −11…−43% (observed, cause open).**
   Elapsed +14–55ms on 50–70ms runs across base/dist mmap+lazy+
   madvise variants; **pwrite-lazy control unchanged** (0.058→0.055s);
   freq identical (1.2GHz), load lower on Dec 18. Not explained by
   load/frequency. Concentrated in mmap/madvise paths → likely
   page-fault/THP/cache-state sensitivity after fixture churn, but
   not proven. Stage0 binaries unchanged. Flagged, not chased:
   rental uses `large` cells where this quanta/state noise is
   relatively smaller, and Stage0 is a comparison lineage, not
   production DPL.
4. **Bash DPL `discard-bash-w1-medium-dpl-n2` +30.1% (expected).**
   The deliberate Q-default standardization (4096 → C default
   2MiB): fewer, larger claims. Direction favorable; n2 only —
   n4 twin unchanged (1240→1240), consistent with claim-size
   effects being topology-dependent at these sizes.
5. **Q-sweep w128 discard cells ±20–67% (mixed).** QS at Q=4MiB/
   16MiB up strongly, Q=256K down ~−23%. At medium sizes w128 runs
   are ~0.2–0.5s (2–5 quanta), so bimodality + short-run noise
   dominates; treat as noise until post-fix rerun.
6. **Pipe-ZC / synth / stream cells: stable.** Direct-splice pipe
   cells attested `splice` with 0 fallbacks in spot probes;
   `prod-pystream-…-dpl` 286→301 MB/s; synth-memcpy flat (576→578);
   synth-compute −13% (484 vs 556, n=3, short-run noise range).
   New synth w256 SMT cells ran clean (476 MB/s memcpy @256w —
   first SMT-axis data point; rental will read it properly).

## Verdict

No production-path regression attributable to the review-fix
rounds: integrity perfect in both runs, median delta −1% (noise),
rung attestation unchanged wherever ZC ran in both runs, and the
one dramatic mover is a now-understood measurement artifact with
a fix landed after this rerun. Two follow-ups worth a post-fix
spot rerun (not full dress): (a) the bimodal discard-ZC cell
family (expect tightened distributions), (b) Stage0 mmap variants
under controlled cache state if rental Stage0 numbers matter.
