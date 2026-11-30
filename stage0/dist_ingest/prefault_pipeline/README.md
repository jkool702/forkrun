# WO-NUMA-PIPELINED-MADV-POPULATE-WRITE-STAGE0 — prefault pipeline prototype

**Standalone, experimental, NOT production.** Does NOT modify or integrate
`stage0/dist_ingest/dist_ingest.c`/`dist_ingest.h`, the existing FAA/backlog
claiming, production Bash/Python frontends, or frozen production files.
Independently buildable; isolated from the existing engine.

## Question
Can a bounded pipeline of speculative destination-slot reservations +
node-local `MADV_POPULATE_WRITE` workers move memory materialization out
of the critical path of NUMA ingest — converting otherwise-idle input-wait
time into useful memory preparation — improving effective ingest
throughput? (Not theoretical `memcpy`/memory bandwidth.)

## Architecture (bounded ring; one shared memfd MAP_SHARED)
Separate: reserve future destination ≠ materialize backing ≠ receive
stdin ≠ `memcpy` into prepared destination ≠ publish ≠ consume ≠ reclaim
+ reprepare. **Reservation is not a claim on input.** No advancing input
offset on reservation; no nonexistent data published; no input accounting
on reservation. Separate reserved/preparing accounting vs actual
received/published.

- `memfd_create` + `ftruncate` + `mmap(PROT_READ|PROT_WRITE, MAP_SHARED)`.
- One shared mapping; slots page-aligned; 2 MiB slots default; configurable.
- **Guaranteed alignment**: reserve **anonymous `PROT_NONE`** oversized range;
  `MAP_FIXED|MAP_SHARED` memfd at **file offset zero** into aligned addr;
  prefix/suffix kept; slot 0 == memfd offset 0; no tail beyond `ftruncate`;
  no partial unmap; validated (`map_base_alignment`); not assumed; 2 MiB
  slot ≠ 2 MiB hugepage (actual `move_pages`; THP shmem; not claimed).
- Total backing bounded `num_nodes × slots_per_node × slot_size` (+ staging
  + bookkeeping, reported); no unbounded future; overflow/dims rejected;
  sparse physical node IDs; not `0..N-1`.
- Prep worker: pin to allowed CPU on node; **per-thread `set_mempolicy`
  (`SYS_set_mempolicy`, `MPOL_BIND` then `MPOL_PREFERRED`) on the CALLING
  thread** (thread doing `MADV_POPULATE_WRITE`); **+ `mbind` slot range**
  (defense in depth; **not a substitute**); shmem semantics documented;
  failed affinity/policy = explicit failure. Worker reserves→`MADV_POPULATE_
  WRITE`→READY only after full success. **Pipeline reader never prepares.**
- Round-robin prepared-slot assignment across nodes; skipping no-ready
  nodes; no new adaptive scheduler.
- **Slot state machine** `FREE→RESERVED→PREPARING→READY→ASSIGNED→COPYING→
  PUBLISHED→CONSUMED→RECLAIMING→FREE`; checked transitions; **generation**
  rejects stale completions; lazy/serial skip PREPARING explicitly; not
  recycled before consumer + reclamation.

## Input (actual stdin; ordered; not file pread)
Single ordered reader; hold ≤1 assigned slot while waiting; preallocated
per-node **staging** (prepared, policy known); `poll()`/`ppoll` input-wait;
partial reads until full/EOF; EINTR; read error; premature/empty EOF;
**empty final read NOT published**; assign actual global offset + valid len
ONLY after bytes received; **explicit `memcpy` staging→dest (NOT read-into-dest; NUMA modes)**;
`uma_direct` reads stdin DIRECTLY into memfd dest (no staging/memcpy);
publish after copy; exactly-once ordered accounting.
Distinguish input-idle (reader blocked on stdin) vs prepared-slot
starvation/backpressure (reader waiting for READY slot).
Identical staging + copy-thread affinity across modes.

## Scope limitation (WO-NUMA-PREFAULT-UMA-DIRECT-BASELINE)
`uma_direct` is a UMA-style direct-ingest baseline within the standalone Stage0
experiment. The current prototype consumer is a single synthetic
integrity-validation/reclamation thread; it does NOT implement production
forkrun scanner, batching, or global worker pool. NOT a full reproduction or
full-stack benchmark of production forkrun UMA; NOT scanner/worker-pool
comparison; ingest/materialization vs full engine distinction preserved; no
performance win required on fake-NUMA UMA hardware. Future full-stack
comparison must feed identical scanner+batching+global worker pool from both
UMA and NUMA ingestion (not implemented here).

## Reclamation (same lifecycle all modes)
Consumer validates (bytes checksum + ordering + no dup/gap/overlap +
generation + no publish-before-copy + not recycled before consumer) →
ack → `CONSUMED→RECLAIMING` → `fallocate(FALLOC_FL_PUNCH_HOLE|
FALLOC_FL_KEEP_SIZE)` on slot → verify rc → `FREE` + generation++ →
reprepare. **No silent fallback; capability failure stops.** Optional
consumer delay. Works when input >> ring capacity; many wraps.

## Modes (same ordered reader/consumer/reclamation; NUMA modes share mapping/ring/staging; only prep differs)
- `uma_direct` (WO-NUMA-PREFAULT-UMA-DIRECT-BASELINE): **UMA-style direct-ingest
  control.** One shared memfd; **one global unsharded slot pool**; reader acquires
  any FREE slot; **direct stdin→memfd read**; **no staging buffer; no memcpy**;
  no `sched_setaffinity`; no `SYS_set_mempolicy`; no `SYS_mbind`; no
  `MADV_POPULATE_WRITE`; no prep workers; no per-node sharding; no node ownership
  (`s->node=-1`); default memory policy + ordinary inherited affinity; `--nodes`
  ignored; `--total-slots N` explicit global slot count (default==slots_per_node;
  ring-capacity parity with NUMA `num_nodes×slots_per_node`); `layout=uma_flat`;
  `numa_placement_applicable=false`; `numa_policy_calls=0`; `numa_affinity_ops=0`;
  `numa_mbind_calls=0`; `numa_madvise_calls=0`; `numa_staging_buffers=0`;
  `numa_prep_workers=0`; `per_node`/`reader_per_node` N/A; `direct_ingest_bytes`;
  `direct_read_syscall_ns`; `direct_receive_elapsed_ns`; reader `RUSAGE_THREAD` faults; `copy_ns`=0 (distinct from
  direct-read; not same operation); same ordered validation + reclamation +
  shutdown; consumer not indexed by invalid node.
  **Standalone experimental control; NOT full production forkrun UMA.**
- `lazy` (NUMA-sharded lazy-preparation; NOT a UMA mode): per-node slots +
  per-slot `mbind` + reader pin + `set_mempolicy` + per-node staging; reserve;
  NO `MADV_POPULATE_WRITE`; copy→normal first-write faults during `memcpy`.
- `serial_madvise`: ingest thread pins + sets policy + `MADV_POPULATE_
  WRITE` synchronously; then input + copy; time included in e2e.
- `pipeline_madvise`: independent node-local workers reserve + populate
  future slots; reader leases only READY; reader idle→prepare overlap;
  reclaim→reprepare; reader not preparing.

## Measurements (machine-readable JSON + Markdown)
e2e wall + B/s + slots + per-node bytes/slots + validity; prep ops/bytes/
per-node time/throughput/latency(min,med,p95,max via campaign)/errno/
awaiting/ready/max-avg lookahead; **overlap**: input-wait vs slot-wait
separate; prep-worker busy; **summed worker-time overlapping input-wait +
union wall-clock any-worker-active** (not worker-sec=wall-sec);
prep-completed-while-blocked; no-prepared count; writer backpressure;
**`prepared_destination_bytes/total_received`** (byte counts only after
successful `MADV_POPULATE_WRITE` before copy); ready-before-assign vs
ready-after-arrival; time-waiting-for-prepared; copied prepared vs lazy;
memcpy wall/per-slot/throughput; **distinct fault scopes `direct_read_*` vs `memcpy_*`
(+ legacy `copy_*`=memcpy-only, `reader_*` total; RUSAGE_THREAD)**; **`move_pages()` placement sampling** (sample count,
per-node, unknown, errors, target, distinguishable, NOT in timed region);
shmem THP + map stats. `madvise()==0` ≠ proven placement/throughput.

## Failure injection seams (`--seam`)
`no-worker-create`, `affinity`, `mempolicy`, `madvise`, `partial-prep`,
`punch-hole`, `consumer`, `read`, `read-eintr`, `eintr`, `read-after-partial`, `copy-corrupt`, `empty-eof`,
`shutdown-prep`, `shutdown-prep-stop`, `shutdown-prep-punch`, `shutdown-reader-input`, `shutdown-reader-slot`,
`stale-gen`, `reader-affinity`, `reader-mempolicy`, `reader-no-create`, `copy-corrupt`, `no-worker-create-nth`. No failed/partial prep → READY; no publish before copy; no
recycle before consumer+reclaim; no stale-gen effect; shutdown joins all;
no deadlock/unbounded; truthful result; no silent drop/dup; no silent
reclaim fallback.

## Build
```bash
make -C stage0/dist_ingest/prefault_pipeline clean
make -C stage0/dist_ingest/prefault_pipeline          # strict diagnostics
make -C stage0/dist_ingest/prefault_pipeline asan-ubsan   # isolated -asan
make -C stage0/dist_ingest/prefault_pipeline tsan         # isolated -tsan
```
Strict `-Wall -Wextra -Wpedantic -Wshadow -Wconversion`; separate
isolated sanitizer artifacts (don't clobber `all`).

## Tests
```bash
python3 -m unittest stage0.dist_ingest.prefault_pipeline.tests.test_prefault_pipeline
```
102 tests: correctness, ordering, no dup/gap/overlap, no premature reuse,
no stale gen, no publish-before-copy, empty/small/exact/partial final,
many wraps, partial reads, EINTR, burst/gap, sparse multi-node,
consumer delay, lazy/serial/pipeline, reclamation, all failure seams,
config validation, state machine.

## Benchmark campaign (four-mode A/B/C/D; identical params; deterministic input+schedule)
```bash
make -C stage0/dist_ingest/prefault_pipeline
python3 stage0/dist_ingest/prefault_pipeline/benchmarks/prefault_bench.py \
    --bin stage0/dist_ingest/prefault_pipeline/prefault_pipeline \
    --out /tmp/prefault-campaign --total-bytes 67108864 --slot-size 2097152 \
    --slots-per-node 2 --workers-per-node 1 \
    --schedules continuous,burst-gap,bursty-variable --burst-size 262144 --gap 0.002 \
    --reps 5 --order randomize [--nodes 0,1,2,3] [--placement-sampling] [--consumer-delay-ns N]
```
Actual stdin/pipe; same deterministic bytes + arrival schedule per mode;
multi-rep; **randomize/alternate order**; raw JSON + stderr logs +
campaign.json + summary.md; total > ring capacity (many generations);
no improvement threshold. Sample `sample_campaign/`.

## Physical-NUMA rental campaign (no source changes; runtime params only)
```bash
make -C stage0/dist_ingest/prefault_pipeline
# discover nodes on the rented machine, then run identical A/B/C/D:
python3 stage0/dist_ingest/prefault_pipeline/benchmarks/prefault_bench.py \
    --bin stage0/dist_ingest/prefault_pipeline/prefault_pipeline \
    --out "$OUT" --total-bytes N --slot-size 2097152 \
    --slots-per-node D --workers-per-node W \
    --nodes "$SPARSE_NODE_LIST" \   # e.g. 0,4 or 1,3 ; CPU affinity handled by worker pinning
    --schedules continuous,burst-gap,bursty-variable --gap G --burst-size B \
    --reps 7 --order randomize --placement-sampling
```
Vary ONLY runtime params (node list, CPU affinity [worker pinning + per-
thread policy], slot depth, input schedule, test size). No source
modifications. Answer questions in CLOSEOUT. **Not production-adopted;
Gate 1 unsigned; no rental authorized by this work order; physical-NUMA
not claimed.**

## Sanitizers
See `SANITIZER_EVIDENCE.md`. NOT claiming existing dist_ingest sanitizer
evidence covers this prototype.

## WO-NUMA-PREFAULT-UMA-DIRECT-CORRECTIONS-1 metric semantics
- **`direct_read_syscall_ns`**: accumulated elapsed around ACTUAL `read()` syscalls in `uma_direct` ONLY. NOT `poll`, input waiting, checksum, consumer, or unrelated work. 
- **`direct_receive_elapsed_ns`**: optional total elapsed for the complete receive operation (INCLUDING `poll`/input-waiting). 
- **`input_wait_ns`**: unchanged (reader blocked on stdin). 
- **faults distinct**: `direct_read_minor_faults`/`direct_read_major_faults` (PER read() syscall; not poll/wait; uma_direct) vs `memcpy_minor_faults`/`memcpy_major_faults` (around staging→dest `memcpy`, NUMA; **0 uma_direct**). `copy_minor_faults`/`copy_major_faults`=memcpy-only aliases; `reader_minor_faults`/`reader_major_faults` legacy reader total; per-node `copy_minflt`=memcpy. Direct-read faults NOT reported under copy names. 
- **`staging_memcpy_ops`**: actual count of staging→destination `memcpy` operations (not boolean); `uma_direct`=0; NUMA=`slots_completed`. 
- **`consumed_stream_fnv1a`**: ordered-consumer FNV-1a-64 over consumed bytes; independent known-answer oracle vs Python-computed expected. 
- **ring parity + validation**: benchmark rejects duplicate node ids + canonicalizes (sorted; sparse ok) == C `normalize_nodes`; per-run `_valid_campaign_run` checks `layout`, `num_slots`, `total_reserved_capacity==num_slots×slot_size`, UMA `num_slots==total_slots==NUMA num_nodes×slots_per_node`, accounting, UMA numa-zero, `staging_memcpy_ops=0`; `valid_campaign_run`, `all_runs_valid`; campaign size computed from actual schedules×reps×modes; `total_slots` recorded. 
- standalone UMA-style ingest control, NOT production full-stack forkrun UMA (see Scope limitation). 

