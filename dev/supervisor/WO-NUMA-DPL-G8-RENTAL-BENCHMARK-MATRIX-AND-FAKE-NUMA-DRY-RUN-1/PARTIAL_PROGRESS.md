# G8 partial progress report (while the corrected re-run continues)

Status at this snapshot: the corrected 10 GiB/tmpfs/diagnostic re-run
is **still executing in the background** (production section, then
Stage0). This note records what is already established and committed;
it will be superseded by the final DRY_RUN_REPORT/STAGE0_RESULTS
rewrite when the re-run completes. Nothing here required stopping
the benchmark.

## Committed and pushed (HEAD == remote `660c3cfe`, verified)

| Commit | Content |
|---|---|
| 5ff886a6 | G8 manifest (109 cells) + runner + inventory/design |
| eb56a3cf | First dry-run package (reports + results, 256MiB/4GiB disk tier) |
| 8ee62716 | Large inputs 4GiB → 10GiB |
| 7f8a89f8 | Stage0 headline → diagnostic integrity (+full spots) |
| ca9d390b | Fixtures from tmpfs by default |
| 660c3cfe | Runner SIZES from manifest only (drift fix) |

## Established findings (complete, from finished runs)

1. **Stage0 ceiling was integrity mode, not materialization.**
   Full-integrity consumer: two scalar FNV-1a passes/byte on one
   thread. Measured: 465 MB/s @256MiB, 1.17 GB/s @10GiB (claimed;
   true-size corrected ≈470 MB/s class). Diagnostic (ordering +
   accounting enforced, no FNV passes): **7.4 GB/s claimed →
   ≈3.0 GB/s true-size corrected** for dist mmap_lazy@4 — the
   historical multi-GB/s regime. No newer Stage0 code exists on any
   branch (tip `48eb8a67` ≡ tree used, minus tracked binaries);
   the change was regime (integrity + producer), not code.
2. **Startup dominated the first dry run.** 256MiB–4GiB cells read
   ~300–430 MB/s end-to-end; the partial true-10GiB data below
   already shows the same workloads at their steady rates.
3. **A manifest/runner SIZES drift was caught and fixed** before any
   invalid numbers were committed as final: fixtures had been
   generated at 4GiB while records claimed 10GiB (×2.5 inflation).
   The invalid dryrun3 artifacts were discarded uncommitted; the
   runner now derives sizes solely from the manifest and asserts
   generated fixture sizes.
4. **Fixtures now live on tmpfs** (`/dev/shm`, verified via
   /proc/mounts in env.json) — no disk/ZFS in measurements.
   Pre-generated, untimed; live input+output ≈20 GiB < 25% RAM cap.
5. **Production confounds identified** (for rental interpretation):
   Bash `-s` spill pass (shared across modes), Python collect-side
   parse (shared), and the DPL queue-window asymmetry (DPL fixed
   L=4 vs legacy adaptive 4→128 — no production change made).
6. **Correctness so far:** every measured run in both dry-run
   generations passed sha256 integrity (0 failures), DPL path
   evidence present only on DPL cells, repeatability ≤5.2% in the
   completed first dry run.

## Partial true-10GiB results (cells already complete, medians)

84 production records at snapshot (of ~623 planned); 12 cells with
full measured sets, 0 integrity failures. Examples (MB/s):

| Cell | Median |
|---|---:|
| bash W2 large DPL@4 | 406 |
| pylocked W1 large UMA / legacy@2 / DPL@4 | 242 / 270 / 267 |
| pylocked W2 large UMA / DPL@2 | 167 / 174 |
| bash W4 qsweep DPL@2 (256K/1M/4M) | 40 / 46 / 45 |
| bash W1 large DPL@4 workers=4 | 255 |

These are interim (shuffled order — completed cells are a random
subset, not a representative slice). The full matrix, Stage0
diagnostic headline cells, repeatability batch, and final reports
follow when the background run completes. Stage0 tree absence at
the frozen commit and rental preconditions are unchanged from
FINAL_REPORT.md.
