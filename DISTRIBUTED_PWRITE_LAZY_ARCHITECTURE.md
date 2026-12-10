# Architecture note — distributed `pwrite_lazy` NUMA ingest

## Existing production data path (audited)

Production forkrun (`main` @ `06937795edd6efe8a7dfab5737dea25e0ce1fe2e`, `forkrun_ring.c`,
unmodified by `_shim.c` which `#include`s it):

1. **Memfd creation / lifetime.** `ring_memfd_create_main` (`__NR_memfd_create`, `MFD_CLOEXEC`,
   fallback without `MFD_CLOEXEC`) creates ONE shared ingress memfd; `ring_numa_ingest*` receives it
   as `outfd`. ONE memfd per ingest instance; no per-node memfd. `ring_fallow` reclaims physical
   pages; memfd lifetime spans ingest + scanners + workers; fds not closed until teardown.
2. **NUMA-sharded destination slices.** `ring_numa_ingest_main` writes a single contiguous global
   byte stream into `outfd`; `current_offset` (global), `current_major`. Each `ChunkMeta{raw_offset,
   raw_length,target_node,major_id,actual_end,cum_lines}` assigns a contiguous chunk `raw_offset`
   `raw_length` in GLOBAL file-offset space to a `target_node`. NUMA sharding = which node's scanner
   reads a slice, NOT separate backing. Physical placement applied via `set_mempolicy(MPOL_BIND)`
   on the target node before writing the chunk (`g_logical_to_phys_map`). No per-node file; no
   reorder/merge; consumer reads contiguous logical memfd.
3. **Ring allocation & ownership.** `state[]` per node `chunk_queue[META_RING_SIZE]`, `chunk_queue_head/
   tail`, `meta_ring[META_RING_SIZE]` (`META_RING_MASK`); bounded `current_buffer_limit`; per-node
   `FR_MINOR_MASK`; claim/publish then scanner claims; `ring_fallow` ack-driven `PUNCH_HOLE`.
4. **Global file-offset allocation.** monotonic `current_offset += n`; `current_major++`;
   `raw_offset=current_offset`; write appends at output current offset; global logical contiguous.
   Production does NOT require Stage0 `offset(i)=i*Q`; production chunk size is dynamic (2MiB base,
   geometric accum, `mode_byte` align, FR_MINOR clamp, OOM pressure). **Our distributed mode uses
   FIXED Q and maps claim i to logical global range; we publish production `ChunkMeta` at the SAME
   global raw_offset; we preserve production ring/lifecycle; we do NOT blindly substitute Stage0
   physical slot ring.**
5. **Materialization.** `sendfile`/`copy_file_range`/`read+write` into `outfd`, robust EINTR/EAGAIN,
   ENOSPC retry; then publish. **Our mode uses `pwrite()` (no lseek+write; no `MADV_POPULATE_WRITE`;
   no mmap dest; no memcpy dest; no prefault; lazy page allocation) at correct GLOBAL `raw_offset`
   with partial-write + EINTR handling; no writes outside assigned region; no premature publication.**
6. **Publication & consumer visibility.** after bytes materialized: `meta` set, `__ATOMIC_RELEASE`
   store `chunk_queue_head`, `ingest_publish_idx`, `__ATOMIC_SEQ_CST`, `stats_chunks_assigned`,
   `sys_write(evfd_indexer_arr[target])`. Consumer `ring_indexer_numa`/`ring_numa_scanner` reads
   same memfd; `actual_end`/`cum_lines` later scanner. Consumer NOT aware of which executor populated;
   no post-ingest merge. **Our mode publishes in claim order (no premature publication) reusing
   this exact mechanism.**
7. **ring_fallow.** separate consumer reads ack pipe; `fallocate(PUNCH_HOLE|KEEP_SIZE)`; does not
   break absolute integer offset scale; ordered fallow; reclamation only after consume+reclaim.
   **Unchanged.**
8. **EOF/shutdown/cancellation/error.** `n==0` EOF; `NUMA_CHECK_SCANNERS_DONE`; `emergency_abort`;
   `pull_fire_alarm_reason` blasts `evfd_eof_arr`,`evfd_ingest_eof`,`evfd_chunk_done` `999999`;
   `ingest_done` `state[].ingest_complete`, `evfd_ingest_eof`, `ftruncate` truncation safe;
   `limit_reached`. `EXECUTION_FAILURE`/`EXECUTION_SUCCESS`. **Our mode wakes all waiters, cancels
   in-flight claims, no incomplete publish, fail-closed.**
9. **NUMA affinity / memory policy.** `pin_to_numa_node`, `g_logical_to_phys_map`, `set_mempolicy(
   MPOL_BIND)`, `MPOL_DEFAULT`, `FORKRUN_DISABLE_MEMPOLY`, `sched_setaffinity`. Production
   `ring_numa_ingest` uses MPOL_BIND transiently per chunk; scanners pin. **Our persistent executor
   calls `sched_setaffinity` once + `set_mempolicy(MPOL_BIND)` EXACTLY ONCE at startup, reuses it;
   no per-claim policy; no mbind.** (Stricter than production transient per-chunk; default mode
   unchanged.)
10. **Frontends.** Bash `ring_numa_ingest ${fd0} ${fd_write} $FORKRUN_NUM_NODES $ordered_flag`;
    Python `_shim.c fr_py_numa_ingest` -> `ring_numa_ingest_main`. `FORKRUN_NUM_NODES`. **Our mode
    is OPT-IN; default invocation unchanged; selected at this same boundary.**

## Proposed insertion point

Narrowest boundary: `ring_numa_ingest_main`. Add opt-in `mode=distributed-pwrite-lazy` (argv/env),
`nodes`, `claim-quantum`. When set, call new `ring_numa_ingest_distributed_pwrite_lazy_main`,
which REUSES production `state`, `g_state->meta_ring`, `chunk_queue`, `ingest_publish_idx`,
`evfd_indexer_arr`, `evfd_chunk_done`, `pull_fire_alarm*`, `emergency_abort`, `g_logical_to_phys_map`,
`META_RING_*`, `num_nodes`, `outfd`, `infd`. Same downstream scanner/worker/output/fallow. Default
`ring_numa_ingest_main` unchanged. No per-node memfd; no second ring; no second consumer; no
intermediate destination; no assembly.

## Distributed mode (required)

- ONE persistent ingest executor per configured NUMA node (POSIX thread; `-pthread`). Default
  available nodes; user node subset; invalid/offline/cpuset/mem-node-restricted → clear error +
  fail safe; no silent UMA fallback; no silent different policy.
- affinity once to node-local eligible CPUs ∩ original; readback; thread-local policy once:
  `set_mempolicy(MPOL_BIND)` exactly once successfully; reuse; no per-claim; no `mbind`. No silent
  fallback. (`get_mempolicy` readback is policy-established, NOT proof of physical page placement.)
- **Fixed Q.** shared atomic `next_claim`. `claim = atomic_fetch_add(&next_claim,1,relaxed)`.
  logical claim range `[i*Q, min(i*Q+Q, total))`. Q independent of downstream worker batch + Python
  producer write. Regular-file known size + existing chunk policy inspected for provisional default;
  **provisional default Q = 2 MiB** (production `chunk_size` base) NOT 256KiB; user override; final
  choice deferred to physical NUMA. Unknown stream fixed default + override. preserve production
  physical mapping (publish `raw_offset` at global logical; `target_node` assigned; production
  handles placement/ring/fallow); do NOT blindly substitute Stage0 `offset(i)=i*Q` physical slot.
- **Ordered input acquisition.** claim index from FAA == input order. per-claim `input_turn`;
  executor waits `input_turn==i`; reads own local staging (partial/EINTR; rigorous EOF; partial
  final; no zero-byte; cancel speculative claims on EOF; in-flight cancelled; input error cancels +
  wakes; broken pipe); release input order BEFORE `pwrite`; input bytes associated with claim.
  ordered consumption of shared pipe preserved. claim assignment = FAA order, NOT round-robin.
- **pwrite_lazy.** `pwrite(outfd,staging,len,global_raw_offset)` loop partial+EINTR; no `lseek`;
  no `MADV_POPULATE_WRITE`; no prefault; no mmap dest; no memcpy dest; no writes outside assigned;
  unrecoverable→fail; then ordered publish. no incomplete claim.
- **Publication ordered.** reorder buffer; publish claim i only after materialized; `current_major`
  order; reuse production meta/release/evfd. no premature publication. no duplicate/overlap.
- **Cancellation/failure.** shared `cancelled`; `pull_fire_alarm_reason(2)`; wake all waiters
  (input turnstile, ordered publish, claim); fail wakes; cancel in-flight; no indefinite block;
  partial startup cleanup; thread-create fail; sync fail; no incomplete publish; no reclaim before
  consume+reclaim; existing error/exit semantics.
- **External abort wake (parity-1).** A parent-side `ring_abort` sets shared
  `emergency_abort` and blasts `evfd_ingest_eof`/`evfd_chunk_done`
  (`pull_fire_alarm_reason`). DPL's input read co-polls `evfd_ingest_eof` (real
  cross-process wake; on abort it returns cancelled *without draining* the
  eventfd). The private `cv_input` condvar cannot be broadcast cross-process,
  so the input-turn wait uses bounded 50 ms `pthread_cond_timedwait` slices
  that re-evaluate the abort condition — turn handoff and internal
  cancellation remain immediate via broadcasts; the slice only bounds
  external-abort latency. Capacity wait unchanged (alarm-blasted
  `evfd_chunk_done`). No `pthread_cancel`, no input `O_NONBLOCK` change, no
  supervisor thread. Failure publishes no EOF sentinel. In the Bash frontend
  the ingest subshell is death-pipe supervised (`INGEST_DEATH`, type 5):
  abrupt ingest-process death → reap/classify → excuse-if-abort-in-flight →
  otherwise global `ring_abort` + checkpoint. No executor respawn (claim
  state is process-private; whole-run `--resume` is the recovery path).
- **Restart attach (G2, seekable files only).** Opt-in `attach-v1` argv:
  the replacement coordinator re-derives the published frontier from shared
  heads (G1 helper), derives the byte frontier from the final published
  data claim's metadata (never `P*Q` blindly; partial-final must end at
  source size), validates the inherited fd against the original
  `(dev,ino,size,mtim,ctim,origin=0)` identity, repairs only the legal
  one-entry publish-index lag, skips first-run preseed, `lseek`s the shared
  OFD to the byte frontier, seeds absolute baselines
  (`next_claim=input_turn=next_publish=total_claims=published_count=P`,
  byte counters `=B`), and rematerializes every unpublished claim in full.
  Committed sentinel → finisher-only (repair publish/eof idx, re-blast
  counter eventfd, never republish). Non-regular/non-seekable/changed
  sources and any inconsistency reject before shared mutation; production
  `INGEST_DEATH` policy (abort) is unchanged — automatic restart is G3.
  Immutability is an eligibility assumption guarded by the identity tuple,
  not a proof against adversarial mutation preserving metadata.
- **Instrumentation.** per-node + totals: selected nodes, executor count, affinity established,
  mempolicy success + `set_mempolicy` count==1/executor, claims acquired, bytes acquired,
  bytes materialized, write failures, input vs materialization timing, shutdown/cancellation.
  `move_pages`/NUMA-map diagnostic outside hot path; requested vs established vs observed placement;
  fake-NUMA not physical locality. (See `DISTRIBUTED_PWRITE_LAZY_INSTRUMENTATION.md`.)
