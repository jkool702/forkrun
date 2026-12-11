# G8 Stage0 materialization results (fake-NUMA dry run)

**Provenance (explicit):** the Stage0 implementation is **absent at
the frozen G8 commit** (`1ba13bf3` has no `stage0/` tree). All Stage0
legs below ran binaries built from the extracted sibling-branch tree
at `acdfa28581866ee0d4e231d8141d9530e10df949`
(`WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1`),
unmodified, in /tmp. Every Stage0 record carries
`stage0_source_commit=acdfa285…`. These results characterize the
Stage0 *experiment*; they are not production forkrun results and do
not establish scanner/worker/EOF/attach behavior. The rental must
first land this tree at the rental commit (separate WO).

## Variants (from source at acdfa285)

Baseline (`prefault_pipeline` binary, shared-reader):
`uma_direct`, `lazy`, `serial_madvise`, `pipeline_madvise`
(mmap dest + staging memcpy; uma_direct reads direct into dest).
Distributed (`distributed_faa` binary, per-node FAA claimers):
`pwrite_lazy`, `pwrite_serial_madvise`, `pwrite_pipeline_madvise`,
`mmap_lazy`, `mmap_serial_madvise`, `mmap_pipeline_madvise`.
**Distributed mmap without pre-fault (`mmap_lazy`) and with serial
and pipelined pre-fault all exist and were tested.**

## Results (256 MiB continuous file-stdin, integrity=full, 1+5 reps)

Medians MB/s (wall-clock incl. stdin producer from page cache):

| Variant | N2 | N4 |
|---|---:|---:|
| base uma_direct | 480 | (single-pool) |
| base lazy | 449 | — |
| base serial_madvise | 492 | — |
| base pipeline_madvise | 486 | — |
| dist pwrite_lazy | 455 | 459 (Q256K 443, Q4M 480) |
| dist pwrite_serial_madvise | 493 | 490 |
| dist pwrite_pipeline_madvise | 489 | 461 |
| dist mmap_lazy | 469 | 465 (Q256K 490, Q4M 483) |
| dist mmap_serial_madvise | 493 | 487 |
| dist mmap_pipeline_madvise | 491 | 487 |

All runs rc=0 with binary-internal integrity/accounting valid;
repeatability batch: dist-mmap-lazy@4 −1.8%, base-pipeline@2 −5.2%.
Placement sampling was **off** for timed cells (their JSON records
policy/mbind/madvise call counts; on fake NUMA, placement to fake
partitions is not physical evidence — see report §28 caveat).

## Vs historical anchors (WO §29)

Historical medians (1.3–3.1 GB/s) used the Stage0 bench drivers'
producer schedules (burst/feeder patterns) and larger campaigns.
This dry run fed stdin directly from a regular file (continuous
producer, page-cache resident) at 256 MiB — a different producer
regime; absolute rates are therefore **not comparable** and no
regression is claimed. Within this dry run's regime: all variants
cluster 443–493 MB/s (producer/dispatch-bound at this size), mmap ≈
pwrite, prefault forms ≈ lazy, distributed ≈ baseline. The rental
should run the drivers' own campaign profiles (`rental-core`) for
the historical comparison points.

## Classification

- Production forkrun benchmarked: §DRY_RUN_REPORT (separate).
- Stage0-only benchmarked: this file (all 10 variants above).
- Implemented-not-tested: dist_ingest lib policy variants beyond the
  two binaries (FIXED_FAA is the distributed_faa engine itself;
  LOCAL_ADAPTIVE/RELATIVE_ADAPTIVE/CENTRALIZED_INGEST policies have
  no bench binary exercised here — rental-extended territory).
- Not implemented at G8 commit: the entire stage0/ tree (see above).
