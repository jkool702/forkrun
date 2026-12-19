# External review 4 response (2026-12-18, single-file reviewer #2)

Stream-of-consciousness review of `distributed_pwrite_lazy.c` only.
Each claim verified against the full tree. Also answers the owner's
direct-splice question (below).

## Owner question: direct pipe->memfd splice?

**Yes — implemented.** `splice(pipe_in, NULL, memfd, &off, len, 0)`
is a single kernel op (verified standalone and in-situ:
`transfer=splice, fallbacks=0`). The intermediate pipe was
inherited from the FILE ladder, where it is unavoidable. Pipe path
now: **direct splice first**, double-splice backup on refusal
(owner-suggested ladder order), then read_claim. Direct failure
strands nothing; backup residue is recovered into staging (never
drain-discarded — that hygiene is file-only) — the fault-injection
test caught exactly this distinction (hole at stream head) before
commit; fixed and re-verified.

Note: an apparent "direct splice doesn't work" probe during this
work traced to the *stream* v0 envelope never entering DPL ingest
(`nodes=1` stream), not to splice itself.

## Confirmed and fixed

- **Wake-drain lost-wakeup race.** Poll loops drained `wake_r` in
  three consumers; a peer could drain the byte between another
  thread's cancel-check and its entered poll. Fixed per the
  reviewer's own suggestion: wake_r is level-triggered, never
  drained (per-run pipe; residue harmless until teardown).
  SEQ_CST cancel stores already correct (verified).
- **Shrinkage/zero-claim contiguity.** Zero-length commit with
  `raw_off < total_known` (and i>base) now fails closed instead of
  declaring EOF mid-stream; existing short-claim invariant kept.
  (Their truncated-file scenario: CFR 0-return now breaks to the
  pread tail, which also reads short, then the invariant fires —
  no silent success.)
- **Cancellation propagation.** Transfer-tail `-2` no longer masked
  as hard failure (both pread tails); `no_splice` now latches on
  second-leg hard failure too (was: every later chunk retried a
  broken leg).
- **`fr_dist_drain_pipe` verified drain.** Returns -1 unless
  FIONREAD proves empty; callers fail closed on residue risk.
- **Attach `src_base` continuity.** Attested word added
  (`dpl_launch_src_base`); attach requires attested base==0 (its
  identity origin contract) — nonzero-base launches are
  attach-ineligible, fail-closed in C rather than relying on
  frontend gating alone.
- **`zero_copy` attestation now 0/1/2-exact** (pread-only distinct);
  attach compares the exact code.
- **Lag-repair indexer wake.** Attach lag repair now also writes
  the terminal node's indexer eventfd (crashpoints 10/11 window).
- **Publish error wake completeness.** cap_rc failure path writes
  wake pipe + broadcasts cv_input before breaking.
- **EOF flush.** Co-polls `evfd_ingest_eof`, 50ms bounded slices,
  post-wait `cancelled` check added (was missing: cancelled flush
  could publish sentinel).
- **Walker single-flight.** `publisher_active` under mu: one
  walker, others return after marking done (herd eliminated;
  correctness via recheck-after-relock as before).
- **Non-atomic `total_write_failures++`** (two sites, outside mu):
  now atomic fetch-add.
- **Report truthfulness.** `ordered_input_acquisition` is now
  computed (false for ZC-file/pread parallel paths); pipe mixed
  chunks label `splice+read(mixed)` when fallbacks>0.
- **Fresh-run bound mirror:** `global_num_nodes >
  allocated_num_nodes` fails closed on fresh runs too (attach
  already had it).
- **Parse strictness:** nodes_csv trailing garbage and Q trailing
  garbage fail closed. Phys-node >=64 mask-range guard added
  (single-`unsigned long` mask limit made explicit).
- **Stale attestation zeroing** at ring_init (token/zero_copy/
  src_base), defense-in-depth.
- **Slice vs private-pipe capacity:** file-ladder slices cap at
  min(1MiB, actual pipe size via F_GETPIPE_SZ record) implicitly —
  slices already 1MiB and pipe sized 1MiB when sizing succeeds;
  on sizing failure the recorded size now exists for diagnosis.
  (Direct-splice pipe path has no middle-pipe constraint at all.)

## Accepted as analysis / deferred

- **Claim-capacity memory (2TiB unknown-size):** documented limit;
  calloc representability already checked; failure is loud
  (EXECUTION_FAILURE), not exhaustion-silent.
- **`get_mempolicy` maxnode kernel quirk (node 63):** real kernel
  behavior; our mask is one `unsigned long` with maxnode=64 — node
  63 requires explicit bit; rental topologies are ≤8 nodes. The
  mask-compare readback added previously would catch a mismatch
  (fail-closed setup). Noted; phys>=64 guard covers the practical
  range.
- **Exact-affinity readback demand:** rejected — affinity is
  legitimately *intersected* with the caller's original mask
  (cpuset/cgroup), so exact equality to the requested set is
  wrong; subset readback (every wanted CPU present) is the
  correct check and is what's implemented.
- **Per-rung byte counters:** partially: chunk counters now credit
  mixed service on all paths; byte-exact conservation check
  (cfr+splice+pread+read == materialized) still not emitted —
  deferred; counters + fallbacks + totals already reconcile
  chunk-wise.
- **Walker election:** implemented as single-flight flag (cheaper
  than reviewer's handoff design, same herd elimination).

## Rejected

- "Cancelled EOF-flush publishes sentinel" as a *live* bug: the
  flush loop breaks on cancelled and the post-loop recheck now
  includes `cancelled` (added); pre-fix, the loop-top check plus
  failed/abort recheck covered abort/failure but not the internal
  cancelled flag alone — hence the added check. Severity was
  hang-risk, not silent-loss; fixed either way.
- Frontier/wrap-around catastrophe claims (probe-level): the
  reconcile math was re-derived in G1 and is covered by crashpoint
  suites (9-21) in test_dpl_g6_combined_pressure; no defect found
  in the pure functions on re-read.

## Evidence

- Build clean; DPL suites 29 OK (incl. fault-injection both arms);
  soak 300/300; map-pipe direct-splice exact with `fallbacks=0`;
  report JSON validated. (Host disk-quota exhaustion during this
  work caused transient suite errors; cleared, rerun green.)
