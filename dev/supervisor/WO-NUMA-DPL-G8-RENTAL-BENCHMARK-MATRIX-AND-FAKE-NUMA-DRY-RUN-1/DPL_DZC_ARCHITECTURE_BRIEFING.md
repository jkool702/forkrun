# DPL / DZC architecture briefing (for external review)

Branch: `WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`
(all paths below are repo-relative to repo root unless noted).

## 1. What this project is

`forkrun` is a parallel batch-processing frontend with three faces that
share one C substrate ("the engine"): a Bash frontend (`frun.bash`), a
Python frontend (`python/forkrun/`, `map()`/`run()`/`stream()`), and a
lean C launcher ("cleanroom", `forkrun_cleanroom.c`) that Python can
`exec` into so workers fork from a ~3MB address space instead of the
caller's (possibly multi-GB) Python process.

All three drive the same engine in `forkrun_ring.c`: one shared input
**memfd**, per-logical-NUMA-node metadata rings (`meta_ring` +
per-node chunk queues), indexers, scanners, and worker processes that
claim batches. Ingest — getting source bytes into that one memfd —
is the part DPL/DZC replace.

**Terminology.** DPL = "distributed pwrite lazy", the opt-in NUMA
ingest mode (`FORKRUN_NUMA_INGEST=distributed-pwrite-lazy`). DZC =
its "zero-copy" transfer variant (opt-in sub-flag). Both are off by
default; the default paths are untouched.

## 2. The problem DPL solves

The default NUMA ingest (`ring_numa_ingest_main`, `forkrun_ring.c:3062`)
is a **single-threaded serial copier**: one process reads the source,
`splice()`s it into the shared memfd 2MiB at a time, and *chooses* a
target node per chunk by indexer backpressure. Placement of a chunk's
pages is decided by that one copier's `set_mempolicy(MPOL_BIND)` at
write time — the writer thread's policy determines where freshly
faulted memfd pages land. Consequences: ingest is bounded by one
core's copy rate, and the chunk->node assignment is a scheduling
heuristic made by a process that is on no particular node.

DPL keeps the destination and the consumer *identical* (same single
memfd, same rings, same fallow reclamation, same workers) and replaces
only the producer: **one executor thread per selected NUMA node,
each pinned to its node, each materializing the chunks it will own,
fed by a shared atomic claim counter.** The chunk a node-signal
publishes is always a chunk that node physically wrote, under its own
affinity + memory policy — locality by construction, not by a
copier's guess. And because N executors pull in parallel, ingest
scales with node count instead of one core.

## 3. Core data structures and invariants

`distributed_pwrite_lazy.c` is `#include`d textually into
`forkrun_ring.c` (line 10608) so DPL can reuse engine globals
(`state[]`, `g_state->meta_ring`, `chunk_queue`, `evfd_*`,
`g_logical_to_phys_map`, `emergency_abort`, …). It is **not** a second
ring, not per-node memfds, not post-ingest assembly. No `mbind`, no
`MADV_POPULATE_WRITE`, no prefault, no mmap of the destination.

Per-run context `fr_dist_ctx` (`distributed_pwrite_lazy.c:58`):

- `Q` — claim quantum in bytes (default 2MiB,
  `FR_DIST_DEFAULT_Q`; caller-selectable, validated for
  representability).
- `next_claim` — bounded CAS claim counter (`fr_dist_alloc_claim`,
  `distributed_pwrite_lazy.c:335`; capacity-bounded allocation that
  plain fetch-add cannot express without rollback). Claim `i` always
  covers source bytes `[i*Q, (i+1)*Q)` (fresh runs), so claims are
  disjoint by construction and read order is claim order.
- `input_turn` — ordered-acquisition ticket for the serialized read
  path (see §5).
- Reorder buffer: `claim_off[]`, `claim_len[]`, `claim_node[]`,
  `claim_done[]` (capacity = `ceil(total/Q)+4+num_executors` for
  known-size sources — WO1 commit `8071a0f4` added slack for each
  logical executor's terminal out-of-range allocation; finite cap
  otherwise), `next_publish`, `last_target`.
- `total_known` — `fstat` size for regular files, `~0` for pipes.
- Cancellation: `cancelled`/`failed` flags + a private wake pipe so
  a blocked reader wakes promptly on abort/failure. (A 50ms timed
  slice on the input condition variable exists because a
  process-private condvar cannot be broadcast cross-process by the
  parent's abort — documented at `distributed_pwrite_lazy.c:1269`.)

Invariants the code enforces (and the rental harness checks):

1. **One shared memfd.** All executors `pwrite` at absolute offsets
   into the same `outfd`. No per-node files, no later assembly.
2. **Claim order == source order == major id.** `major_id == i`.
   Publication is strictly in claim order even though materialization
   completes out of order.
3. **`target_node == actual writer`.** Recorded from the executor
   that materialized the claim (`claim_node[i] = node`, line 1365).
   Never `i % num_nodes`. This is the locality claim, made auditable.
4. **No premature publication.** A queue entry becomes visible only
   after its bytes are fully in the memfd (`claim_done[i]` set after
   `pwrite`/transfer completes), admitted by the backpressure gate
   (§6), head release-stored, then `ingest_publish_idx` advanced.
5. **EOF is an ordinary sentinel, not an abort.** After the last
   data claim, a zero-length `ChunkMeta` at `major == total_claims`
   on node `(last_target+1) % num_nodes`, then `ingest_eof_idx` and
   the production `999999` blast on `evfd_ingest_eof`. Cancellation
   never publishes EOF (fail-closed).
6. **Accounting closes exactly.** `total_acquired ==
   total_materialized == published_bytes` and
   `next_publish == published_count == total_claims`, verified at
   join before EOF is published (lines 1827-1833).

## 4. Executor lifecycle (per node)

`fr_dist_executor` (`distributed_pwrite_lazy.c:1183`), one thread per
selected logical node:

1. **Placement setup** — `fr_dist_setup_node` (line 367), once per
   executor, fail-closed:
   - Resolve logical->physical node via `g_logical_to_phys_map`.
   - `sched_setaffinity` to (node's CPU set ∩ original affinity),
     with readback verification; empty intersection is fatal.
   - `set_mempolicy(MPOL_BIND, {phys})` **exactly once** at startup
     (no per-claim policy calls, no `mbind`), with `get_mempolicy`
     readback where available. Readback proves *policy*, not
     physical page placement — the report says so explicitly.
   - **EPERM degradation:** Docker's default seccomp profile denies
     `set_mempolicy` with EPERM (CI-proven; podman allows it). Since
     affinity still holds, EPERM uniquely degrades that executor to
     affinity-only placement — loudly logged, `mempolicy_ok=0` in
     the report. Every other errno stays fail-closed.
2. **Claim loop:** atomic FAA on `next_claim`; compute
   `raw_off = claim_origin + (i - claim_base) * Q` (the origin/base
   terms exist for restart-attach, §8; fresh runs are `i*Q`);
   `want = min(Q, total - raw_off)` for known-size sources; stop
   claiming past known EOF.
3. **Acquire + materialize** (§5), then under `c->mu` commit the
   descriptor `{claim_off, claim_len, claim_node = self}`,
   release the input turn, and `pwrite` the staged bytes (or the
   un-transferred tail, in zero-copy mode).
4. **Publish:** set `claim_done[i]`, call
   `fr_dist_publish_locked`, which walks `next_publish` forward
   while contiguous claims are done.

## 5. Getting bytes: two acquisition paths

### 5a. Default (serialized read + pwrite)

For pipes/unknown-size sources (and regular files without DZC), the
input turn serializes acquisition: only the executor whose claim ==
`input_turn` reads, via `fr_dist_read_claim` — an interruptible,
poll-based full read into a staging buffer. The mutex is **not**
held across the blocking read (wake pipe + `evfd_ingest_eof` are in
the poll set). After the read, the executor commits its descriptor,
advances `input_turn`, broadcasts, unlocks, and only then `pwrite`s
— so input order is claim order, but materialization (the `pwrite`,
which faults pages under the executor's node policy) runs in
parallel across executors. That split — ordered acquisition,
parallel placement — is the design's center.

### 5b. Zero-copy (DZC), regular files

With `zero_copy=1` and a regular-file source, executors skip the
input turn entirely: offsets are explicit, so transfers run fully
in parallel; only the descriptor commit is serialized. Bytes move
via `fr_dist_transfer_chunk` (line 955), a ladder mirroring the
engine's own `ring_copy_main`:

1. **`copy_file_range(infd@raw_off -> outfd@raw_off)`**, ≤8MiB
   slices. One in-kernel copy, no staging buffer.
2. **Double-splice** through a per-executor pipe (1MiB slices; the
   file->pipe leg is mutex-serialized across executors — concurrent
   splicing from one shared source file is catastrophically slow in
   the kernel, project history).
3. **`pread` into staging**; the commit tail `pwrite`s the
   not-yet-resident remainder at `raw_off+copied`.

The inherited fd offset is honored: `src_base` is captured at
entry for regular files (the shell `{ read hdr; frun …; } <file`
idiom), memfd offsets stay claim-relative, source offsets are
`base + raw_off`. (Attach forces base 0 by its identity contract.)

Each rung latches off run-wide on first refusal
(`EXDEV/EOPNOTSUPP/EINVAL/ENOSYS` for CFR, `EINVAL/ENOSYS/EOPNOTSUPP`
for splice); `ENOSPC/ENOMEM` retries with a 10ms fallow-reclaim
sleep, as the ring copy loops do. Mid-transfer failure resumes the
tail via `pread`, so `copied_out` (bytes already resident) can be
`< got`; the descriptor commit handles the split. (On a second-leg splice failure the in-pipe residue is explicitly
drained-and-discarded before any reuse (`fr_dist_drain_pipe`) —
the fallback `pread`s the same range, but residue left in the pipe
would otherwise be spliced at the next chunk's offset or block the
next file->pipe splice. Pipe input is different again: bytes
spliced out of the source pipe cannot be re-read, so the pipe-ZC
fallback *recovers* them from the private pipe into staging before
reading the remainder. Both paths were repaired and fault-tested
per external reviews R1-F1/F2, 2026-12-18.)

Measured reality on the dev host: CFR returns `EXDEV` for
file->memfd from both tmpfs and ZFS, so the ladder serves by splice
there (attested honestly, §7). Whether CFR fires on the rental
filesystem is an hour-one measurement, not an assumption.

### 5c. Zero-copy, pipe input

`fr_dist_transfer_pipe_chunk` (line 1094): the caller already holds
the input turn (single-file-at-a-time by construction, so no
multi-splicer hazard and no extra mutex). Data moves by **direct
splice source-pipe -> memfd** (one kernel op; the same form
`ring_copy_main` uses for UMA pipe ingest). The intermediate pipe
is only unavoidable in the *file* ladder, where no direct
file->memfd splice exists. Ladder order: direct splice first;
on refusal, one double-splice slice through the per-executor pipe
(residue recovered into staging, never discarded — pipe bytes
cannot be re-read); then `fr_dist_read_claim`. Polls the same
wake set as the read path (level-triggered wake pipe, never
drained) so an abort interrupts a stalled producer identically.

A fourth configuration, **pread-only** (`pread-v1` token /
Python `dpl_pread_only=True`), pre-latches both rungs off: parallel
explicit-offset `pread` with no turn and no splice mutex. It exists
to measure whether the splice rungs beat plain parallel pread on
cold-cache/NFS-like sources (single-file review Hunch 1).

`sendfile` was evaluated as a candidate rung and **rejected on
measurement**: file->memfd sendfile worked everywhere CFR failed
but ran slower than read+pwrite on this host (2579 vs 2930 MB/s at
1GiB). It is not in the ladder.

## 6. Publication and backpressure (M3/M4)

`fr_dist_publish_locked` (line 655) publishes in claim order.
Before exposing each entry it calls the admission predicate
`fr_dist_capacity_ok(c, target, major)` (line 523), **without
holding `c->mu`** (unlock -> wait -> relock -> recheck):

- **Queue admission:** `Qn = chunk_queue_head[target] -
  chunk_queue_tail[target] < L`, where `L` is production's own
  `state[0].chunk_buffer_limit` (floor 4). Deny iff `Qn >= L`.
  The G7A fix lives here: a *negative* `Qn` is a scanner over-claim
  reservation (tail fetch-added past head); denying publication
  there deadlocks (producer waits for tail progress, scanner waits
  for the publish that restores `Qn=0`), so over-claims are admitted
  — the publish writes the very slot the scanner reserved.
- **Meta-ring bound (F-NUMA1 P):** `major < oldest +
  META_RING_SIZE/2`, where `oldest` is the minimum unfinished
  `min(indexer_major, scan_claim_major)` over nodes with unpublished
  work. This bounds metadata recycling independently of the queue
  check.
- Waiting polls `evfd_chunk_done` (a wake *hint*, EFD_SEMAPHORE —
  never treated as a credit) plus the private wake pipe and the
  abort channel `evfd_ingest_eof`, in bounded 50ms slices, then
  rechecks the authoritative predicates. No lost wakeup (check
  before wait), no lock held across the wait, and no unbounded
  park: predicates that flip without a chunk_done token (indexer
  progress) are still observed within one slice.

On publish: fill `meta_ring[major]` (`raw_offset`, `raw_length`,
`target_node`, `major_id`), append `major` to the target node's
chunk queue, release-store the head, store
`ingest_publish_idx = major+1`, fence, bump stats, and signal
`evfd_indexer_arr[target]` if an indexer waits. EOF publication
(`fr_dist_publish_eof`, line 723) additionally waits for thequeue
to drain below 4 (production flush rule) before the sentinel.

## 7. Attestation and reporting (how a run proves what it did)

Two independent records:

- **Launch attestation** (in shared state, written by fresh DPL
  entry *after all argument validation, before any read or spawn*;
  fields first, fence, token release last —
  `distributed_pwrite_lazy.c:1713`): `dpl_launch_{token,infd,outfd,
  global_nodes,q,mode_code,selected_mask[8]}` in `g_state`
  (`forkrun_ring.c:1785`). `mode_code` 1 = NUMA-aware, 2 =
  NUMA-blind. Readers: Bash builtin `ring_dpl_launch`
  (`forkrun_ring.c:10745`), shim `fr_py_dpl_launch`
  (`python/forkrun/_shim.c:1851`). The Python parent validates the
  attestation against what it requested before trusting a restart.
- **JSON report** (`fr_dist_report`, line 1427) to
  `$FORKRUN_NUMA_INGEST_REPORT`: mode, executor count, Q, claim/
  acquired/materialized totals, write failures, per-node
  `{affinity_ok, mempolicy_ok, set_mempolicy_calls, claims, bytes,
  input_ns, materialize_ns}`, `one_shared_memfd/no_mbind/
  no_per_claim_policy/pwrite_lazy/ordered_input_acquisition/
  ordered_publication` booleans, `numa_blind`, `placement_mode`
  (`numa-aware|numa-blind`), `zero_copy`, the **actual transfer
  rung served** (`copy_file_range|splice|mixed|read_pwrite`) and
  rung counters (`zc_cfr_chunks`, `zc_splice_chunks`,
  `zc_pipe_chunks`, `zc_fallbacks`). It carries an explicit note:
  requested != established != observed placement; `get_mempolicy`
  readback is not physical locality; fake-NUMA is not physical
  NUMA. (A separate rental-side tool audits physical placement via
  `move_pages` queries; that is measurement gear, not product code.)

## 8. Restart-attach (generation 2)

If the ingest process dies mid-run, fresh restart would lose or
duplicate work. DPL supports **attach**: a replacement ingest
re-derives the exact published frontier from shared state and
resumes appending at the byte frontier `B`, with no re-read and no
gap.

- **Frontier reconciliation** — `fr_dpl_frontier_reconcile`
  (line 810, pure/no globals, shared verbatim with the engine-side
  accessor `ring_dpl_frontier`, `forkrun_ring.c:10619`, and unit
  tests): from per-node `chunk_queue_head` snapshot +
  `ingest_publish_idx` + EOF word + terminal entry, derive the
  data-claim frontier `P` (head release-store is the commit;
  `publish_idx` may legitimately lag by one). Inconsistent state =
  fail closed, never normalized.
- **Identity** — source tuple `dev:ino:size:mtim:ctim:origin(0)`
  captured pre-launch (`fr_py_dpl_source_identity`,
  `_shim.c:1868`; Bash `ring_dpl_source_identity`,
  `forkrun_ring.c:10697`). Attach revalidates by `fstat` (offset
  irrelevant); seeks to `B`; refuses on any mismatch, on abort in
  flight, or on non-seekable/non-regular sources.
- **Derivation** — `fr_dpl_attach_derive` (line 874) computes `B`
  and `last_target` from the terminal published entry; counters
  seed from `(P, B)` so accounting stays cumulative across
  generations. A committed EOF attaches as finisher-only (re-blast
  `999999`, re-report, exit success).
- Attach never re-attests (gen-1 attestation governs), never
  re-seeds `evfd_chunk_done`, and must explicitly repeat the
  blind/zero-copy tokens (`numa-blind-v1`/`zero-copy-v1` argv
  tokens, parsed order-independently at line 1529; unknown tokens
  fail closed).

## 9. NUMA-blind mode (control measurement, not an architecture claim)

Blind runs are bit-identical twins of aware runs — same shard
count, claims, Q, publication — with *enforced placement removed*,
to separate distributed-scheduling benefit from locality benefit in
benchmarks. Logically it requires multi-node DPL (rejected loudly
otherwise at every frontend).

- DPL side: `fr_dist_setup_node` early-returns (no affinity, no
  mempolicy); attestation `mode_code=2`; report
  `placement_mode":"numa-blind"`.
- Engine side (the one frozen-file change, justified in
  `dev/supervisor/WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1/TRACK3_NUMA_BLIND.md`):
  `forkrun_ring.c` gained `g_numa_blind` (line 1485), read from
  `FORKRUN_NUMA_BLIND=1` at `ring_init` (line 2428), gating three
  pin sites — indexer (3731), scanner (4308), worker-inc (8025).
  Poisoning `g_logical_to_phys_map` was rejected because worker
  node resolution reverse-lookups would break.
- **Ordering is part of the contract:** the env must be armed
  *before* `ring_init` (children inherit the global). Python:
  `fr_py_set_dpl_blind` (`python/forkrun/_shim.c:1799`) called from the single
  init site `_executor_core.init_engine` (`python/forkrun/_executor_core.py:448`)
  on every NUMA init, always set-or-unset explicitly so no state
  leaks between in-process runs; a substrate without the setter
  fails loudly rather than silently running aware. Bash: exported
  before `ring_init` (`frun.bash:1488`). Cleanroom: set/unset
  before `fr_py_init_numa` (`forkrun_cleanroom.c:3051`).
- Blind consumers validate attestation `mode_code==2`; aware
  consumers require 1. A mismatch means "not the run requested"
  and fails closed.

## 10. Frontends: how DPL/DZC are selected

Selection is explicit opt-in at every layer; there are no ambient
defaults and no silent fallbacks between modes.

**Engine dispatch.** `ring_numa_ingest_main` (`forkrun_ring.c:3062`)
checks mode arg/env `FORKRUN_NUMA_INGEST=="distributed-pwrite-lazy"`
and tail-dispatches to `ring_numa_ingest_distributed_pwrite_lazy_main`.
Explicit argv beats env in the DPL entry itself (line 1546).

**Bash (`frun.bash`).** Flags `--dpl` family: env contract
`FORKRUN_NUMA_INGEST=distributed-pwrite-lazy`,
`FORKRUN_NUMA_INGEST_NODES=<csv>`,
`FORKRUN_NUMA_INGEST_CLAIM=<Q>`, plus blind/ZC arms
(`FORKRUN_NUMA_BLIND=1`, `FORKRUN_NUMA_INGEST_ZC=1`) validated loud
at lines 1488-1505 (both require DPL mode; exported before
`ring_init`). Stock launch at line 1737 invokes the DPL builtin
directly with blind/ZC tokens appended iff armed. Post-mortem
restart: the ingest-death handler validates `ring_dpl_launch`
attestation + source identity (`ring_dpl_source_identity`) before
forking one attach replacement; ambiguity aborts.

**Python in-process (`python/forkrun/run.py`).**
`map(..., dpl=True, dpl_nodes=..., dpl_q=..., dpl_numa_blind=...,
dpl_zero_copy=...)`. `_dpl_cfg_from_kwargs` (line 1055) is the
single constructor/validator (blind/ZC require `dpl=True`; blind
requires a multi-node request). `_numa_fork_pipeline` (line 11575)
captures source identity in the parent before forking the ingest
child, which calls `lib.fr_py_dpl_ingest(..., blind, zero_copy)`
(line 11688). On unexpected ingest death, `_check_ingest_death`
(line 9596) routes to `_dpl_try_restart` (line 9631): validates
attestation (token, mode_code vs requested placement, mask, global
nodes), revalidates identity, checks no abort in flight, consumes
the single attempt, forks the attach replacement with the *original*
Q/mask and current blind/ZC flags. Clean-exit EOF is validated via
`fr_py_dpl_frontier` (sentinel present, `H == P+1`) before success
is believed. The shim (`python/forkrun/_shim.c:1819`) builds the
argv (`attach-v1`/`numa-blind-v1`/`zero-copy-v1` tokens) and calls
the DPL entry directly — no Bash `get_string_value` dependence.
ctypes signatures: `python/forkrun/_bindings.py:279`.

**Cleanroom launcher (`forkrun_cleanroom.c`).** Python's
`_cleanroom_eligible` envelope admits DPL (fresh runs only,
identity logical->physical map only) and transports `--dpl-q`,
`--dpl-blind`, `--dpl-zc` (`python/forkrun/run.py:2247`). The launcher re-validates
(identity map `0..N-1`, `--dpl-q` requires `--nodes>1`, blind/ZC
require `--dpl-q`, lines 2633-2702), arms blind env before init,
and its spill child calls `p_dpl_ingest(..., attach=0, blind, zc)`
then prints the attestation line (lines 3215-3233). Anything
outside the v1 envelope declines *before* consuming input and the
parent falls back to the in-process reactor path (warn, never
raise — the envelope is opt-in acceleration). **Restart-attach is
not implemented in the launcher** (fresh runs only; ingest death is
fatal there — its own options comment at `forkrun_cleanroom.c:233`
says so). Attach exists in the in-process Python and Bash paths.
(Corrected per external review R1-F5, 2026-12-18; an earlier draft
of this briefing overclaimed attach parity across frontends.)

**`stream()`** reaches the same DPL ingest through the husk of the
NUMA pipeline (descriptor sources only); the serialized-pipe
acquisition (§5a) and pipe zero-copy (§5c) apply.

## 11. Failure model

- Executor setup/read/write failure => `fr_dist_fail`: publish
  cancellation, wake via private pipe, executors exit,
  **no EOF sentinel**, ingest returns failure, parent aborts the
  run. Partial claims are never published.
- Parent abort (`emergency_abort`) is rechecked at every phase
  boundary; the read path is poll-interruptible; the input-turn
  wait re-evaluates on 50ms slices (cross-process condvar limit,
  §3). Zero-copy transfers check cancellation per slice.
- Failures are never retried implicitly inside DPL. The one
  sanctioned recovery is parent-driven restart-attach (§8),
  gated on attestation + identity + no-abort, exactly once.
- `ENOSPC/ENOMEM` on the memfd is treated as transient (fallow
  reclaim sleep + retry) in both retained paths — the memfd is
  RAM-backed and the fallow punches holes after consumption.

## 12. Source map (start here)

| Concern | File | Anchors |
|---|---|---|
| DPL core (ctx, executors, publish, EOF, report, attach) | `distributed_pwrite_lazy.c` | ctx:58, setup:367, admission:523, publish:655, EOF:723, frontier:810, ZC ladder:955, pipe-ZC:1094, executor:1183, report:1427, main:1513 |
| Engine integration / dispatch | `forkrun_ring.c` | dispatch:3062, include:10608, attestation state:1785, `ring_dpl_frontier`:10619, `ring_dpl_launch`:10745 |
| NUMA-blind engine gates | `forkrun_ring.c` | `g_numa_blind`:1485, init read:2428, indexer pin:3731, scanner pin:4308, worker pin:8025 |
| Python shim entry points | `python/forkrun/_shim.c` (+ decls `forkrun_shim.h:48`) | `fr_py_dpl_ingest`:1819, `fr_py_dpl_launch`:1851, identity:1868, frontier:1886, `fr_py_set_dpl_blind`:1799 |
| Python config/launch/restart | `python/forkrun/run.py` | cfg ctor:1055, cleanroom argv:2247, death check:9596, restart:9631, fork pipeline:11575 |
| Blind env arming (single init site) | `python/forkrun/_executor_core.py` | `init_engine`:448 |
| ctypes signatures | `python/forkrun/_bindings.py` | :279 |
| Bash frontend | `frun.bash` | validation/init-arming:1484, stock launch:1731 |
| Cleanroom launcher | `forkrun_cleanroom.c` | flags:2556, validation:2633, env arm:3047, spill call:3215 |
| Tests (DPL core) | `python/tests/test_dpl_*.py`, `UNIT_TESTS/g6_controller.py`, `g7b_*.py`, `g7d_*.py` | crash-point/attach/admission suites |
| Tests (blind / ZC) | `python/tests/test_dpl_numa_blind.py`, `test_dpl_zero_copy.py` | affinity-absence, attestation mode 2, rung accounting, exactness |
| Soak + rental harness | `dev/supervisor/WO-NUMA-DPL-G8-…-1/diag/soak_exactness.py`, `run_g8_benchmarks.py`, `analyze_runs.py` | randomized exactness fuzz; manifest-driven cells; §10 criteria scorer |
| Design/evidence trail | `dev/supervisor/WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1/` (TRACK1_SCANNER_WEDGE.md, TRACK3_NUMA_BLIND.md), `WO-NUMA-DPL-G8-…-1/` (DESIGN.md, RENTAL_RUNBOOK.md §10, PREP2_REPORT.md) | wedge root-cause, blind justification, pre-registered criteria |
| `stage0/` tree | `stage0/dist_ingest/` | separate historical prototype lineage; **not** the production DPL — do not confuse the two |

`stage0/` deserves a warning for reviewers: it is an earlier
standalone experiment (prefault/madvise pipelines, own binaries)
landed byte-for-byte for benchmark comparison. Production DPL does
none of that — no prefault, no madvise, no mmap destination.

## 13. Known limitations / open questions for reviewers

1. **Physical-NUMA evidence does not exist yet.** All numbers so
   far are single-socket fake-NUMA (`numa=fake=4`, all CPUs on every
   node). Whether aware beats blind on real NPS1/NPS4 hardware —
   the locality thesis — is exactly what the pending rental
   measures, with thresholds pre-registered in
   `RENTAL_RUNBOOK.md` §10 (e.g. |Δ|<2% ⇒ the benefit is
   scheduling, not locality; say so).
2. **CFR may never fire on real filesystems** into a memfd
   (`EXDEV` observed on tmpfs and ZFS here). The ladder is honest
   about which rung served, but the "zero-copy" name then means
   splice-served. The rental diag pack probes this in hour one.
3. **Placement is policy-verified, not page-verified, in the hot
   path.** `set_mempolicy`+readback proves the policy was set;
   page-level proof requires `move_pages` audits (rental gear).
4. **Serialized acquisition** (§5a) still funnels pipe/unknown
   sources through one reader at a time (by necessity — pipes have
   no offsets). DZC removes the second copy but not the turn.
5. **Cleanroom DPL v1 limits:** fresh runs only, identity map
   only. Non-identity subsets and restart-attach exist
   in-process but decline in the launcher envelope. Overcommit
   (logical nodes > physical) is NOT a limitation: WO1 `8071a0f4`
   fixed claim-capacity sizing, and @8-over-4 is verified on both
   frontends (`python/tests/test_dpl_overcommit.py`, 14 tests).
6. **Frozen-file sensitivity:** `forkrun_ring.c` is treated as
   frozen except the minimal blind gates; reviewers should diff
   those hunks specifically (lines 1485, 2428, 3731, 4308, 8025)
   and judge whether the justification (no existing disable knob;
   map-poisoning breaks worker resolution) holds.
7. **Admission subtlety:** the eventfd is a hint, predicates are
   rechecked — but the wait has no timeout. A wedged consumer that
   never signals and never consumes would park publication
   indefinitely (bounded in practice by emergency-abort polling
   via the private wake pipe on failure paths). Worth a reviewer's
   eye on liveness under a stalled scanner.
8. **Abort wakeup on the admission park — fixed, with a residual
   asymmetry now documented.** The admission wait now co-polls
   `evfd_ingest_eof` (the abort blast channel) alongside
   `evfd_chunk_done` and returns without draining it on abort,
   mirroring `fr_dist_read_claim` — previously the chunk_done
   token was drained on every wake, so an abort blast arriving
   with a progress wake could be consumed unseen. Residual: a
   scanner *alive but permanently stalled* (not dead, no abort)
   still parks publication indefinitely — that is the
   backpressure contract itself (production's gate behaves the
   same way), and the rental harness bounds it with timeouts.
   An in-DPL progress watchdog is a possible future hardening,
   not present today. (External reviews R1-F4/R2-2.)
