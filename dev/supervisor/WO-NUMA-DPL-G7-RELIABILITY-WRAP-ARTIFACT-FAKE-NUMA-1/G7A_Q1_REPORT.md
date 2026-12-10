# G7A — G6 Q1 intermittent hang: diagnosis and closure

**Disposition: [G7A CLOSED — DPL DEFECT]**

## Summary

The G6 Q1 hang is a real production deadlock in the DPL admission
predicate interacting with the scanner's documented over-claim race
(F15). It is not a controller flake. Fixed in `eea68209`
(`fr_dist_capacity_ok` in `distributed_pwrite_lazy.c`): removed the
`Qn < 0` fail-closed deny so the predicate matches the ordinary ingest
gate form `(h - t) < limit`. Post-fix saturated soak: **100/100 pass**.

## Reproduction (with diagnostics)

Original G6 evidence (one in-suite hang, ~1/11, idle machine at the time
of the other ten) had no live diagnostics. G7A added failure-time
snapshots to the controller (`1460985a`: descendant tree, per-thread
syscall/state/wchan, fds identities, trace tail, release dirs — captured
before any kill).

- Idle soak: 100/100 pass (g7a-soak/).
- Loaded soak (8 burners): hang at run-018 — ingest had *completed*
  (3072 HEAD_PUBLISH + EOF by replacement) but downstream drain never
  finished in 75 s; driver in pselect, scanners/workers alive.
- Saturated soak (24 burners): hang at run-008 with the smoking gun in
  the observer trace: replacement executor spinning on
  `target=0 major=1488 h=742 t=743 Qn=-1 L=4 queue_result=DENY` —
  repeated ADMISSION_BLOCK/WAIT_RETURN cycles with head < tail.

## Mechanism

1. Scanner claim path (`core_scanner_loop`, forkrun_ring.c): a thief
   scanner selects a steal target from a backlog snapshot
   (`ready_head > tail`), then unconditionally
   `fetch_add(&chunk_queue_tail, 1)`. If the home scanner (or another
   thief) claims the last ready chunk in between, the fetch-add
   over-claims: `tail = head + 1` for a slot not yet published.
   This is the documented F15 over-claim; the scanner then meta-waits
   for `ready_head > claim_idx`.
2. DPL publisher: `fr_dist_capacity_ok` denied when `Qn = head - tail
   < 0` ("fail-closed"). With tail = head+1, Qn = −1 → deny → the
   ordered publisher can never publish the next chunk to that node →
   head never advances → indexer ready never advances → over-claiming
   scanner waits forever → tokens keep waking the publisher to the
   same deny. Permanent cycle, no abort involved.
3. Ordinary ingest never deadlocks here: its gate is
   `if ((h - t) < current_buffer_limit) break;` — negative occupancy
   *passes* and publishes into the reserved slot, resolving the
   over-claim. DPL's extra `Qn < 0 ||` clause diverged from that
   production semantics. Post-EOF the scanner meta-wait has an escape
   (`eof_idx posted && head <= claim_idx`), which is why the run-018
   manifestation (ingest completed, drain stuck) differs in detail
   but shares the over-claim root: an over-claimed slot at/after the
   sentinel leaves a scanner waiting on ready that the indexer will
   never publish for that slot.

Amplifiers: the queue-companion fixture releases both scanners from
the interlock simultaneously (synchronized race start) and CPU
saturation widens the check→fetch_add window — hence idle 100/100 but
loaded ~1/8–1/18 reproduction. Combined-pressure cells (no synchronized
scanner release) did not fire in ~25 runs, consistent with a narrow
race window.

## Fix (eea68209)

`distributed_pwrite_lazy.c:fr_dist_capacity_ok`: deny iff
`Qn >= current_buffer_limit` only (comment cites the ordinary gate and
the over-claim semantics; test-observer stash updated to match).
F-NUMA1 window evaluation unchanged and still bounds meta recycling;
queue slot safety unchanged (publish writes slot `head&MASK`, whose
claimant is the waiting scanner). No scanner/ring.c change.
Regression checks added in `test_dpl_standalone_core.c`: over-claim
(Qn=−1) admits restoring publish; over-claim at the half-ring boundary
still F-denies.

## Verification

- Standalone core: PASS (incl. new checks).
- Targeted G6 cells on rebuilt test artifacts (build2): Bash stock
  combined PASS, Python locked combined PASS.
- Soak from zero under saturation (24 burners): **100/100 PASS**,
  no leaked descendants (g7a-soak-fixed/).
- Pre-fix baselines for contrast: idle 100/100 pass (race latent),
  loaded hang at run-018/30, saturated hang at run-008/50.

Note: production embedded payloads still carry the old predicate until
G7C synchronizes artifacts from current source (eea68209) — tracked
there, not silently shipped.

## Residual uncertainty

The run-018 downstream-stall manifestation is attributed to the same
over-claim root via the post-EOF meta-wait escape analysis, but was not
stack-captured at the stuck scanner (watcher capture was overwritten by
later captures — watcher bug, since fixed by the controller snapshot
which is now authoritative). If a hang recurs post-fix, the controller
snapshot (failure-diagnostics.json) is the first evidence to read.
