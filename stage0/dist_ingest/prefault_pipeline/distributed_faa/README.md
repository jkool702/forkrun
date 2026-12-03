# distributed_faa — WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1

**Standalone, experimental, NOT production.** Isolated Stage0 prototype in its
own directory. Does **not** modify or integrate `forkrun_ring.c`,
`forkrun_ring.h`, `forkrun_substrate.h`, `substratestubs.c`, any production
file, `stage0/dist_ingest/dist_ingest.c/.h`, the `prefault_pipeline` baseline
`prefault_pipeline.c`, or `prefault_bench.py`. Baseline cells run the
**existing** `prefault_pipeline` binary + **existing** `prefault_bench.py`
driver **unchanged**; metrics are not reinterpreted. **No production
integration. No merge. No physical rental. No Gate 1.**

## Question
Combine **fixed-size per-node FAA claiming** with the existing NUMA ingestion +
memory-prefault strategies. Compare, over a full cross matrix:
- destination materialization **pwrite** vs **mmap**;
- preparation **lazy** vs **serial_madvise** vs **pipeline_madvise**;
- fixed claim quantum **256 KiB / 512 KiB / 1 MiB / 2 MiB / 4 MiB**;
- against the **unchanged** shared-reader Stage0 baseline (`uma_direct`,
  `lazy`, `serial_madvise`, `pipeline_madvise`).
**No presumption any combination is faster.** Measure; report tradeoffs.

## Architecture: shared-reader baseline vs new per-node FAA
**Baseline (unchanged `prefault_pipeline`):** a single ordered shared reader
thread reads sequential stdin and assigns slots; per-slot `mbind`; per-thread
`set_mempolicy` called repeatedly; `MADV_POPULATE_WRITE` prep variants; ordered
consumer. **New `distributed_faa`:** **one persistent FAA claimer/ingest
executor per configured NUMA node**; a shared input-order turnstile; per-node
bounded slots; persistent per-thread NUMA policy; no shared reader.

### One FAA claimer per NUMA node
Exactly `num_nodes` persistent claimer threads; `faa_claimers == num_nodes`;
`faa_claimers_created == num_nodes`. The ordered consumer + a separate
controller + (for pipelined) one prep helper per node are NOT claimers.
**Sparse physical node IDs** supported; node list sorted + deduped; duplicate
or invalid node ids rejected; node must be online with a non-empty permitted
CPU intersection (**fail closed**).

### Why fixed-size claims eliminate chunk-size epochs + global chunk-size supervisor
Claim quantum **Q is immutable for the whole run**. There is no adaptive
sizing, no epochs, no scheduled chunk-size transitions, no supervisor
coordinating changes, no cross-node work stealing, no cross-NUMA tail
expansion. Claim length = Q except a correct **final partial claim** (shorter
final tail). No global ingest scheduler. The controller may create resources,
start workers, collect results, coordinate shutdown — it **never** participates
in claim allocation or per-claim scheduling. (`--claim-size` default 256 KiB;
supported 256K/512K/1M/2M/4M; rejects non-integral slot counts + alignment
violations.) **Claim size is independent of `--continuous-chunk-size`.**

### Fixed-size shared FAA allocator
One **cache-line-aligned (64B) 64-bit atomic** `next_offset`. Per claim:
```
offset = atomic_fetch_add_explicit(&next_offset, Q, memory_order_relaxed);
```
returned value = logical input byte offset owned. `atomic_is_lock_free`
reported. **Checked 64-bit overflow** (`off <= UINT64_MAX - Q`, else cancel +
fail closed). No duplicate/overlapping ranges; no gaps; claim index =
`offset/Q` recorded but FAA byte offset is authoritative. FAA op count +
accumulated FAA call time measured separately. Claims per node, bytes per
node, claim min/median/p95/max, completion imbalance, canceled-after-EOF,
node distribution, per-claim records (`claims_log`) reported.

### Slot acquire before claim; bounded per-node slots
A claimer **acquires a FREE node-local slot BEFORE issuing its FAA claim**, so
it cannot lose an input range for lack of destination capacity. Shared memfd
ring (`MAP_SHARED`, `memfd_create`, `ftruncate`, aligned reservation, slot0 at
memfd offset 0, **no `mbind()` on destination ranges in this path**).
- **Logical byte offset** (FAA) is distinct from **physical ring-slot offset**.
- Capacity Q per slot; **4 MiB available ring capacity per configured NUMA
  node**; `slots_per_node = 4 MiB / Q` (16/8/4/2/1); `uma_direct` baseline
  uses matching global total slots. Non-integral slot counts + alignment
  violations rejected.
- **Bounded lookahead**: number of in-flight/queued claims ≤ node slot
  capacity. (Reserved/prepared capacity tracked separately from
  actual received/published/consumed bytes.)

### Slot lifecycle (checked transitions + generation)
`FREE→RESERVED→PREPARING→READY→ASSIGNED→COPYING→PUBLISHED→CONSUMED→RECLAIMING→FREE`
(+`QUARANTINED`). `PREPARING→READY` only on successful complete preparation;
**failed/partial preparation never READY**. **No reuse before successful
consumption + reclamation. No publish before materialization. No stale
completion effect** (generation re-checked). **Consumer ack before slot
reuse.** **Successful hole-punch reclamation before FREE**
(`fallocate(FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE)`, rc verified, counted/
timed); **quarantine on failed reclamation** (not silent FREE). `invalid_slots`
/`quarantined_slots` reported; no slot left in-flight at shutdown.

### Sequential stdin ordering without a central ingest supervisor
Multiple executors cannot read arbitrary byte ranges from a pipe. Shared
**input-order turnstile** on `next_input_offset`. Sequence per claim:
1. acquire node-local FREE slot; 2. FAA claim; 3. prep (strategy); 4. wait
until `next_input_offset == my_offset` (or EOF); 5. read exactly the claim's
expected length from **actual sequential stdin** into node-local staging,
**partial reads + EINTR**, `poll`, read error, premature/empty EOF;
6. advance `next_input_offset`, wake others once bytes are safely in staging;
7. **release input-order gate BEFORE `pwrite`/`memcpy`**; 8. materialize;
9. publish completion. **The turnstile does NOT allocate claims, change claim
size, or schedule executors; it only orders sequential-stdin assignment.** The
next executor reads its next range while another completes materialization.
**Not a global ingest supervisor.** (The existing `uma_direct` baseline is
unchanged.)

### EOF + speculative claims
If a claim gets fewer than Q bytes and reaches EOF: record exact final length;
mark global stream EOF; wake all; **cancel all outstanding claims at/beyond
actual EOF**; reclaim already-prefaulted unused slots; **no zero-byte slots
published**; no reserved/prepared bytes counted as received; no post-EOF
claim becomes valid work. Zero-byte claim at EOF reclaimed without
publication. Tested at exact claim boundary + mid-claim + multiple speculative
cancellations. No executor blocks indefinitely past final length.

## Destination-materialization variants (same everything else)
Both use the SAME actual stdin stream, logical claim ranges, node-local
staging allocation, input-order turnstile, destination geometry, completion/
publication, ordered consumer, reclamation, integrity. Only the destination
write differs.
- **`pwrite`**: after ordered read into staging, `pwrite(memfd, staging, len,
  phys)`; **not** shared file offset / `lseek+write`; **partial writes +
  EINTR**; verify all expected bytes written before publication; preserve
  logical offset separately from physical slot offset; count calls, bytes,
  retries, elapsed. memfd is the common backing object. **MAP_SHARED mapping
  of the same memfd retained** for MADV + placement + consumer validation;
  preparation targets exact pages `pwrite` updates; verified experimentally
  `pwrite` updates shared pages + consumer reads exact bytes.
- **`mmap`**: `memcpy(map + phys, staging, len)`; MAP_SHARED same memfd;
  owning executor; final partial correct; memcpy op count, bytes, elapsed;
  **checksum scans NOT in memcpy timer**.
**No hidden third path.** pwrite is not silently turned into mmap; mmap is not
direct-stdin. (baseline `uma_direct` is the unchanged direct-stdin control.)

## Preparation strategies (distributed)
- **`lazy`**: no `MADV_POPULATE_WRITE`; claim→slot→turnstile→read→materialize;
  normal first-touch in actual destination write. One claimer per node; no
  separate prep helper.
- **`serial_madvise`**: claimer itself synchronously `MADV_POPULATE_WRITE`
  its claimed slot **after claim, before waiting for input turn**; synchronous;
  included in e2e; same persistent policy; **no extra `set_mempolicy`**.
- **`pipeline_madvise`**: retains one claimer per node + **one bounded
  node-local prep helper per node**. Claimer acquires FREE slots, FAA-claims,
  enqueues descriptors in bounded node-local queue, continues claiming until
  in-flight/slot limit, processes own claims in logical order, replenishes as
  slots consumed/reclaimed. Helper: own persistent CPU affinity + own single
  `set_mempolicy`, `MADV_POPULATE_WRITE` exact destination range, marks READY
  only after successful complete preparation, **never claims, never reads
  stdin, no per-claim policy change**. Failed/partial prep never READY;
  reclaim/quarantine. **No global prep manager / claim scheduler.** Prep
  helper policy calls reported separately from claimer calls.

## Per-thread NUMA initialization (fail closed)
Each claimer + prep helper, in its own thread, before entering steady state:
1. capture/inherit **original permitted CPU mask**; 2. construct **full
node-local mask = node cpulist ∩ original**; 3. `sched_setaffinity` **entire**
mask; 4. **read back + verify** effective affinity (no CPU outside, requested
retained); 5. **`set_mempolicy()` EXACTLY ONCE** at init (default `MPOL_BIND`
to assigned node; `--mempolicy preferred` optional; **single explicit op; NO
silent fallback; NO automatic per-claim policy change; NO `mbind()` on
destination ranges in this path**); 6. **`get_mempolicy()` readback**;
7. allocate + first-touch own staging under policy; 8. **startup barrier**
until all required executors initialized successfully. **If init fails, fail
closed.** Reported per claimer + prep helper: `set_mempolicy_calls==1`,
`get_mempolicy_calls`, effective policy, nodemask bit, affinity ops,
effective CPU mask/count, observed CPU samples, node id, init duration,
startup ok/fail. **Critical invariant: exactly one successful
`set_mempolicy()` per claimer at init; zero additional in steady-state loop.**
Global `numa_mbind_calls==0`, `numa_set_mempolicy_calls`, etc. **Successful
policy setup is NOT proof of physical page placement.**

## Memory placement + THP
Physical placement measured, not inferred. `move_pages()` **query mode**,
**bounded batches**, while pages **resident + before reclamation**; sampling
**not inside** copy/prep timers; **separate accounting**; **not** queried
after hole-punch. Reports effective policy per claimer + prep helper; actual
destination page residency per intended node; off-node + unknown samples;
placement query errors; `placement_query_available`; `placement_inconclusive`.
**Unavailable/permission-denied → inconclusive, NOT success.** (A dedicated
placement pass / `--placement-sampling`; placement runs not used as primary
throughput evidence unless overhead excluded/separately accounted.)
**THP**: records machine actual THP (`/sys/kernel/mm/transparent_hugepage/
enabled`, `shmem_enabled`, `defrag`), page size, mapping alignment.
**`MADV_NOHUGEPAGE`** optional on destination mapping (`--nohugepage`);
**system-default vs nohugepage** runtime comparison prepared. **256 KiB claim
< typical 2 MiB hugepage**; multiple claims may interact; **logical claim
ownership ≠ physical page ownership**; page residency measured. Placement-
focused THP comparisons at minimum for **256 KiB + 2 MiB** across PWRITE/MMAP
+ preparation strategies (rental-extended). **Not presuming THP should be
disabled.**

## Ordered consumer + integrity + reclamation
Single synthetic ordered consumer (same as Stage0 baseline; **not** production
scanner/worker-pool). Processes completed claims **in logical input order**
even if nodes materialize out of order; correct sequence reconstruction; no
gaps/overlap/duplicate; **exact received==materialized==published==consumed**;
reserved/prepared separate. **Full-integrity mode**: independently validate
input + destination; per-claim checksums; **ordered-stream checksum vs
independent known-answer** (FNV-1a-64); checksum ops + ns. **Diagnostic mode**:
byte-integrity checks disabled; explicitly reported; **never claims passed**.
Consumer ack before reclaim; hole-punch before FREE; generation++; stale
rejection; quarantine; correct drain/stop on failure + EOF. No publication
before materialization.

## Instrumentation
Per node + per claimer + per prep helper + global. See `RESULT_SCHEMA.md`.
Topology (sparse ids, node CPU lists, full effective mask/count, observed CPU,
policy mode, init duration, startup status, prep helper count/status). FAA +
claims. Input (actual reads, bytes, partials, EINTR, EOF, input wait, gate
wait, feeder generation, producer write/flush, intended/actual sleeps,
**broken-pipe count NOT backpressure**). Materialization (pwrite calls/retries/
bytes/time; memcpy ops/bytes/time; prep time/ops; readiness before/after
input; prepared vs lazy bytes; hole-punch; thread create + `pthread_join`
elapsed [join includes waiting for completion, **not** pure syscall overhead]).
**Overlap**: input wait, slot wait, prep busy, prep completed during input
wait, **summed worker time**, **unique overlap-union wall time**, prefault
lookahead + queue depth. **Summed worker-time ≠ wall-clock overlap.**
Integrity + accounting + invalid/quarantined + process/worker exit status.
**Thread creation + join time.**

## Claim-size / producer granularity
`--claim-size` (default 256 KiB; supported sizes). Claim quantum independent
of producer write size. Benchmark driver separate `--continuous-chunk-size`
(**not** `--burst-size`); same producer schedule + write size for every
compared mode in a cell. **Primary producer write size 256 KiB.** Feeder
sensitivity submatrix with **4 MiB producer writes**. Feeder effects reported
separately from claim size.

## Benchmark orchestration (matrix)
`benchmarks/distributed_faa_bench.py`. Builds cells; actual pipe; identical
input pattern + schedule + producer write size; randomized balanced order
(`--seed`); raw evidence preserved; **mixed campaign any invalid → nonzero**;
exact expected/actual/valid counts + missing cells; complete matrix manifest.
Profiles: `local-smoke`, `rental-core`, `rental-extended`; `--dry-run` /
`--manifest-only` prints full matrix + total count before execution. Explicit
`--claim-size`, `--continuous-chunk-size`, `--input-size`, `--nodes`,
`--reps`, `--seed`, `--out`, `--timeout`. **Baseline through unchanged
`prefault_bench.py`.** See `RENTAL_MATRIX.md` for exact rental-core (670) +
rental-extended manifests + counts + external process-group watchdog.

## Build + test
```bash
make -C stage0/dist_ingest/prefault_pipeline/distributed_faa clean
make -C stage0/dist_ingest/prefault_pipeline/distributed_faa            # strict diagnostics
make -C stage0/dist_ingest/prefault_pipeline/distributed_faa asan-ubsan-lsan
make -C stage0/dist_ingest/prefault_pipeline/distributed_faa tsan
python3 -m unittest discover -s stage0/dist_ingest/prefault_pipeline/distributed_faa/tests -p 'test_*.py'
python3 stage0/dist_ingest/prefault_pipeline/distributed_faa/benchmarks/distributed_faa_bench.py \
    --out /tmp/dfa --profile local-smoke --nodes 0,1,2,3
```
See `SANITIZER_EVIDENCE.md`. **Sanitizer coverage of the unchanged baseline
does NOT cover this new source.**

## Non-goals (explicit)
No adaptive claim sizes; no chunk-size epochs/transitions; no global
chunk-size supervisor; no global per-claim ingest scheduler; no cross-NUMA
tail worker expansion; no cross-node compute work stealing; no production
scanner/worker-pool integration; no production `dist_ingest` modifications;
no new production default; **no physical rental**; **no Gate 1**. No
production changes; **no merge**. Standalone Stage0 ingest/materialization
experiment, **not** a full scanner/worker-pool benchmark.

## Fake NUMA vs physical NUMA
**Local fake-NUMA validation only** on the i9 workstation (numa=fake; sparse
ids; node-local masks; set_mempolicy + readback; move_pages queryable). All
50 local cells (30 new + 20 baseline) functionally validated. **Fake NUMA is
NOT physical NUMA evidence.** Physical placement/THP/performance conclusions
require the prepared physical rental; **no physical rental performed.**


## Shared-memfd architecture (WO-NUMA-PREFAULT-FAA-SHARED-MEMFD-ARCHITECTURE-CONFORMANCE-1)

**Exactly ONE destination memfd per ingest instance.** A single `memfd_create`
+ `ftruncate` + one `MAP_SHARED` mapping (`mmap` at memfd offset 0). All
node-local FAA claimers write into that **same** memfd (`memfd_create_count==1`);
there is **no per-node destination memfd**, no intermediate per-node file, and
**no post-ingest assembly / destination-to-destination copying**. The ordered
consumer reads the complete input from the **same** shared memfd + shared
mapping. **Staging buffers are per-claimer temporary `MAP_PRIVATE|MAP_ANONYMOUS`
scratch, NOT destination storage.** Verified by executable tests + `fstat`
identity (`st_dev`/`st_ino`) + memfd creation counter; raw fd integer equality
not relied upon. No production behavior change.

**NUMA sharding** is represented by ownership of **regions within the common
memfd** (per-node owned bounded slots; claims assigned by per-node FAA), not
separate backing files. Production forkrun likewise uses **one continuous
memfd**, NUMA-**sharded chunks** in it, **global absolute integer offsets**,
and `ring_fallow` **`fallocate(PUNCH_HOLE)`** to free physical memory *without
breaking the absolute integer offset scale*.

**Global offset space.** Claim `i` has logical input `offset(i)=i*Q`,
`length(i)=min(Q, total-offset(i))` (EOF/partial-final preserved);
`s->input_off == i*Q`; `claim_index=offset/Q` recorded; claims audit shows
disjoint ordered coverage `[0,total)`. **Logical byte offset (FAA) is distinct
from physical destination placement.** In this experiment physical placement is
a **bounded ring slot within the one memfd** (`physical_slot_mapping=bounded-
ring-over-single-memfd`; `s->offset`, capacity Q; `hole_punch` reclaims +
slot reuse; **not** a separate backing file and **not** per-node-relative
storage; **no later translation/assembly**; consumer ordered-reconstructs
global order + reads each slot in place; NOT requiring reassembly into another
file). This models production's *single shared memfd + NUMA sharding + global
absolute offsets + hole-punch reclaim*; the exact production `ring_fallow`
global-offset-preserving (non-slot-reusing) layout is documented separately
below. **A common memfd does not by itself prove physical NUMA locality;**
page placement requires `move_pages()` verification on actual NUMA hardware.

```
   producer (sequential stdin/pipe)
        |
   ordered acquisition (shared input-order turnstile; FAA claim; immutable Q)
        |
   +----+-----------------+------------------+
   | node0 staging        | node1 staging    | nodeN staging   (TEMPORARY, not dest)
   +----+-----------------+------------------+
        | ordered turnstile released BEFORE materialization
        |
   node0 --pwrite/memcpy-->|
   node1 --pwrite/memcpy-->|   ONE SHARED MEMFD (global offset space)
   nodeN --pwrite/memcpy-->|   per-node disjoint regions; hole-punch reclaim
        |                (same memfd; same MAP_SHARED mapping; no per-node file; no assembly)
   ordered consumer <------+
        reads complete input from ONE shared memfd/mapping in global order
```

**Difference from production `ring_fallow` (documented, not hidden):** this
experiment uses a **bounded 4 MiB/node slot ring** with **slot reuse** +
hole-punch reclamation before reuse; production `ring_fallow` punches consumed
offsets and (per its documented invariant) does **not** break absolute integer
scale. Both share ONE memfd + global-scale offsets + hole-punch + no per-node
backing. Consumer in this experiment **ordered-reconstructs** global order;
production NUMA scanners read disjoint global slices of the same memfd. **No
material difference on the requirement invariant** (one shared memfd; global
offset space; NUMA-sharded regions; no per-node destination; no assembly).
**Physical slot reuse in this experiment is experiment-specific lifecycle,
not per-node storage.** See `SHARED_MEMFD_CONFORMANCE.md`.
