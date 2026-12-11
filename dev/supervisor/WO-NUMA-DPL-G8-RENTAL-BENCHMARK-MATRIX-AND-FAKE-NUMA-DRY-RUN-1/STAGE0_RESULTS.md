# G8 Stage0 materialization results (fake NUMA, final)

**Provenance:** Stage0 implementation absent at frozen G8 commit;
all legs built unmodified from sibling-branch tree
`acdfa28581866ee0d4e231d8141d9530e10df949` (tip `48eb8a67` differs only
by removed tracked binaries), extracted read-only to /tmp. Every
record carries `stage0_source_commit`. Stage0-only evidence — not
production forkrun results. Landing the tree at the rental commit is
a precondition (separate WO).

## Integrity-mode finding (the ~450 MB/s ceiling)

Full-integrity consumer: two scalar FNV-1a passes/byte on one thread.
Measured ceils: 465 MB/s @256MiB (madvise, dry run 1), 1.17 GB/s
claimed→~470 MB/s true-size @4GiB spike, **470–521 MB/s @10GiB THP**
(full spots below). Diagnostic integrity (ordering+accounting
enforced, FNV skipped — the historical headline regime since the
Nov 30 steady-state branch) removes that ceiling entirely.
Branch search across all refs found no newer Stage0 code: the
multi-GB/s change was regime (integrity + producer), not code.

## THP tier results (10 GiB tmpfs stdin, diagnostic unless marked)

| Variant | N2 | N4 |
|---|---:|---:|
| base uma_direct | 3323 | (single-pool) |
| base lazy | 4166 | — |
| base serial_madvise | 4171 | — |
| base pipeline_madvise | 5712 | — |
| dist pwrite_lazy | 6973 | 8234 (Q256K 7431, Q4M 8779) |
| dist pwrite_serial_madvise | 3111 | 3911 |
| dist pwrite_pipeline_madvise | 4542 | 4292 |
| dist mmap_lazy | 6641 | 7828 (Q256K 3903, Q4M 5890) |
| dist mmap_serial_madvise | 3319 | 4799 |
| dist mmap_pipeline_madvise | 5776 | 5990 |
| full-integrity spots | base-lazy 493 | mmap_lazy 470, pwrite_lazy 521 |

MB/s medians, 1 warmup + 5 measured, zero integrity failures.
THP=always + shmem=always in env.json for this batch.

**Readings (fake topology only):** diagnostic rates 3.1–8.8 GB/s
(median range across cells; max cell median 8779 MB/s) —
materialization itself is not the production bottleneck (production
end-to-end ~0.4–1.1 GB/s is dispatch/collect/order-bound). Prefault
pipeline forms lead their families at N2; distributed forms scale
N2→N4 with claimer threads on shared CPUs (not a locality result).
Full-integrity spots confirm byte-content correctness per family at
the FNV ceiling (~0.5 GB/s), independent of prep strategy — the
checksum, not the materialization, is being measured there.

## Vs historical anchors (WO §29)

Historical 1.3–3.1 GB/s used campaign feeder schedules at smaller
sizes. This dry run: direct file-stdin (unthrottled producer) @10GiB
diagnostic = 3.1–8.8 GB/s — above the historical table, consistent
with producer-generation having been the historical limiter (owner
hypothesis, supported). Regimes differ; rental should also run the
drivers' `rental-core` campaign profiles for anchor comparability.

## Classification

- Stage0-only benchmarked: all 10 variants + 3 full spots (above).
- Implemented but not tested: dist_ingest lib policies beyond the
  two bench binaries (LOCAL/RELATIVE/CENTRALIZED_INGEST).
- Not implemented at G8 commit: entire `stage0/` tree (see provenance).
- Production forkrun: DRY_RUN_REPORT.md, separately.
