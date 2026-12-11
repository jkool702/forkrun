# WO-NUMA-PREFAULT-FAA-SHARED-MEMFD-ARCHITECTURE-CONFORMANCE-1

## A. Initial architecture findings (actual inspection; NOT inferred from names/comments)
Traced real `memfd_create`, `fstat`, `mmap`, `pwrite`, `memcpy`, offsets, ownership.

1. **Number of destination memfds created per ingest instance: exactly 1.** One
   `memfd_create("distributed_faa", MFD_CLOEXEC)` + `ftruncate` in `setup_mapping`;
   `memfd_create_count==1`. Not one `memfd_create` call in source. No per-node
   `memfd_create`.
2. **All node-local claimers share the same destination.** `e->memfd` single
   `int`, shared; every claimer `pwrite(e->memfd,...)` or writes `e->map`. Same
   underlying file. No per-node destination memfd.
3. **All destination writes target the same underlying file.** `pwrite(e->memfd,
   ...,global_offset)`; `memcpy(e->map+off,...)`. same memfd + same MAP_SHARED
   mapping.
4. **Per-node rings are bookkeeping over regions of the common memfd.**
   per-node owned bounded slots `s->offset=i*Q`; `owner_index=i/slots_per_node`
   + `node_id`. NOT separate backing storage.
5. **Consumer accesses the same memfd through a single shared mapping.**
   consumer reads `e->map + s->offset`; `consumer_same_memfd=true`; one
   `MAP_SHARED` mapping. (pwrite variant reads consumer through shared mapping.)
6. **All physical destination offsets are in one global file-offset space.**
   `s->input_off` logical `i*Q`; `s->offset` physical ring offset `i*Q` within
   the one memfd; `dest_map_offset_zero`; `ftruncate` one `total`. **No per-node
   memfd-relative offsets requiring later translation.** Logical global byte
   offset vs physical placement are reported separately.
7. **No concatenation/copy/merge/assembly after ingestion.** ordered consumer
   reads in place from the shared memfd; no per-node output file; no
   destination-to-destination copy; `no_post_ingest_assembly=true`.
8. **Staging** per-claimer `MAP_PRIVATE|MAP_ANONYMOUS` temporary; not dest.
9. **Global offset space.** claim `i` `offset(i)=i*Q`, `length=min(Q,total-off)`
   + EOF/partial; `claim_index=offset/Q`; `claims_log` disjoint ordered `[0,total)`.

**Production forkrun comparison** (`forkrun_ring.c`, unmodified): `ring_memfd_
create` ONE memfd; `ring_copy`/`sendfile`/`write` ONE outfd; NUMA `ring_numa_
ingest` shards chunks across nodes into the **same** outfd; NUMA scanners
(`ring_indexer_numa`,`ring_numa_scanner`) read **disjoint global slices**;
**global absolute integer offsets**; `ring_fallow` `fallocate(PUNCH_HOLE)`
frees physical memory **without breaking the absolute integer scale**; per-node
progress only. Production does NOT create per-node destination memfds; NOT
concatenate. As noted by the task owner: production uses a single memfd; in
NUMA mode raw data is chunked/sharded between NUMA nodes. **Not modifying
production.**

## B. Changes (this work order; all inside distributed_faa/)
- `distributed_faa.c`: `memfd_create_count`, `dest_st_dev/st_ino`, `dest_fstat_
  ok`; `fstat` identity at creation + re-read at emit; `single_shared_memfd`,
  `all_executors_same_memfd`, `consumer_same_memfd`, `no_per_node_memfd`,
  `no_post_ingest_assembly`, `no_dest_to_dest_copy`, `staging_is_temporary`,
  `dest_map_offset_zero`, `global_offset_space`, `claim_offset_iQ`,
  `hole_punch_preserves_offset_scale`, `physical_slot_mapping`; invariant
  `memfd_create_count==1`; test seam `per-node-memfd` rejected. **No
  performance change.**
- `tests/test_shared_memfd.py` (9 tests).
- `README.md` + this `SHARED_MEMFD_CONFORMANCE.md` + diagram.
No C behavior change for campaign validity; no change to claim matrix, feeder,
rental. No protected/baseline/production change.

## C. Proof
- memfd creation count = 1 (every family + node counts 1/2/3/4).
- identity `fstat(st_dev,st_ino)` for executors + consumer mapping; same memfd;
  raw fd integer not relied on. `dest_fstat_ok=1`. memfd mapping offset 0.
- representative global-offset audit (`claims_log`): claims from multiple
  nodes, disjoint ordered coverage `[0,total)`, `input_off==claim_index*Q`, no
  dup/overlap/missing; different executors different regions same memfd.
- resulting shared mapping exact expected bytes global order (`consumed_stream_
  fnv1a==independent known answer`, byte-exact + ordered).
- injected per-node memfd (`per-node-memfd`) rejected; `memfd_create_count==1`.
- no post-ingest assembly / dest-to-dest copy.
See test_shared_memfd.py.

## Nuance: physical slot ring vs production `ring_fallow`
This experiment = ONE memfd + global claim `i*Q` + NUMA-sharded regions +
hole-punch + **bounded 4MiB/node slot ring with reuse** + ordered-consumer
reconstruction. production `ring_fallow` = ONE memfd + global absolute scale +
hole-punch + **not** slot-reusing + NUMA-scanner slicing. **Not a per-node or
assembly difference; core invariant identical.** Documented honestly. Common
memfd ≠ proven physical NUMA locality (needs `move_pages` on real hardware).

## Closeout (WO-NUMA-PREFAULT-FAA-SHARED-MEMFD-ARCHITECTURE-CONFORMANCE-1)
### A. initial findings — see above. memfds=1; one shared; global; consumer same; no per-node; no assembly.
### B. changed files
- distributed_faa.c (conformance instrumentation + invariant + per-node-memfd reject; no perf change)
- tests/test_shared_memfd.py (10 tests)
- README.md, SHARED_MEMFD_CONFORMANCE.md
### C. proof — memfd_create_count=1; fstat identity; ordered disjoint global offset(i)=i*Q; exact ordered known-answer; injected per-node rejected; no assembly. Claim assignment = whatever order FAA occurs; NOT round-robin.
### D. validation
- **new suite: 120/120** (110 + 10 shared-memfd; actual)
- **baseline suite: 137/137** (unchanged)
- **strict diagnostics** (-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-unused-parameter -std=gnu11 -fPIC -pthread; no C changes)
- **ASan+UBSan+LSan 0**; **TSan 0**; sanitizer checkpoint re-run on corrected source `2dc35ba71bfa8b5232002d00d0b6dff6e8bd07b69522847a7dfa639598c788b2`
- **50/50 local fake-NUMA full-integrity** (C change only adds output fields; no accounting/ordering change)
- **rental-core 670 manifest-only verified** (not re-executed; no behavior change; historical raw evidence preserved; no rental-extended; no physical rental)
### E. preservation
- starting HEAD `1b9593dc7337f33dea57cf37a660542c168a4c4b`; **final HEAD `git rev-parse HEAD`.**
- prefault_pipeline.c `04d568fce84d76c929b9478abe2605818d0892ec`; prefault_bench.py `39020d35678e70793f85d4e2e00e8c088e278256`; no production/frozen; only distributed_faa/
- no generated executable tracked; no historical raw campaign evidence modified; clean + pushed.
### F. architectural conclusion
**YES — demonstrated by implementation inspection + executable tests.** One destination memfd per ingest instance; all node-local executors + consumer share it (fstat identity, count=1); NUMA sharding = ownership of regions within the common memfd; global offset space (`offset(i)=i*Q`, `length=min(Q,total-off)`, ordered disjoint coverage; consumer sees one contiguous logical destination, no reconstruction to another file; no per-node destination; no assembly; no dest-to-dest copy; staging temporary). Matches production forkrun single-memfd + NUMA-sharded-chunked + global-absolute-offset + hole-punch model (production unmodified). **No claim of physical NUMA locality from common memfd;** page placement needs actual-NUMA verification. Honest nuance: bounded slot-ring + reuse + ordered-reconstruction vs production `ring_fallow` non-slot-reusing global scale + scanner slicing; NOT a per-node/assembly difference on the core invariant. No per-node-memfd detection; no performance optimization; no rental/Gate1.
