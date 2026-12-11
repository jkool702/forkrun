# CLOSEOUT — WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1

**Stop after isolated implementation + tests + local fake-NUMA validation +
benchmark orchestration + complete rental package. No production changes. No
merge. No physical rental. No Gate 1. Stop for independent review.**

## Commits
- **Starting commit:** `612942b4ba999f3e003eb1e2afae6d623c5a9698`
- **Original implementation checkpoint:** `612942b4ba999f3e003eb1e2afae6d623c5a9698` + first branch commits; **corrected HEAD at start of FEEDER-SCHEDULE validation:** `7c4750b8f1e10e4abd16c4b262cfef1730ed7f58`; **current corrected HEAD:** `git rev-parse HEAD`.
  (see `git rev-parse HEAD`; CLOSEOUT committed separately)
- **Branch:** `WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1`
- **Clean status:** `git status --short` empty (excluding no untracked; built
  binaries removed; `__pycache__` not committed; `distributed_faa` executable removed, not in diff). **Not merged.**
- **Pushed status:** pushed to `origin` branch; **not merged** to main.
  (No physical rental; no Gate 1.)

## Changed-file list (new isolated directory only; nothing protected modified)
```
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/Makefile
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/README.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/RENTAL_MATRIX.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/RESULT_SCHEMA.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/SANITIZER_EVIDENCE.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/benchmarks/distributed_faa_bench.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/distributed_faa.c
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/asan_ubsan_lsan.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/local_matrix_manifest.json
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/source_checkpoint.txt
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/tsan.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/watchdog_smoke.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_distributed_faa.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_watchdog.py
```
Root: `stage0/dist_ingest/prefault_pipeline/distributed_faa/`. **No production
files, no frozen files, no baseline files changed.**

## Protected / baseline byte-identical (closeout verification)
- `forkrun_ring.c` `b4ec5fb2bad66001fe8d86e09017890273590e91` ✓
- `forkrun_ring.h` (absent at base; not created) ✓
- `forkrun_substrate.h` `94175f07f49cca17522d6e99126a07764f492993` ✓
- `substratestubs.c` `412ec6ca21e5206e7372d7ce9d950c9d1b44dfae` ✓
- `stage0/dist_ingest/dist_ingest.c` `4a1798c45e659a11d07db3b9b2e792d94e7fcf96` ✓
- `stage0/dist_ingest/dist_ingest.h` `026dd6dbe71c3331b57e9292c07c1781929f0c76` ✓
- `stage0/dist_ingest/prefault_pipeline/prefault_pipeline.c` `04d568fce84d76c929b9478abe2605818d0892ec` ✓ (required baseline C blob)
- `stage0/dist_ingest/prefault_pipeline/benchmarks/prefault_bench.py` `39020d35678e70793f85d4e2e00e8c088e278256` ✓ (required baseline Python blob)
- `git diff <base> HEAD -- <protected...>` empty. **No production integration.**

## New source / benchmark / test hashes (sha256)
```
21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7  distributed_faa.c
f69e1458c990302f6a84b838c1b7c80cee5f6a30cd951348a9b68bf6b8cb6488  Makefile
0a4b6a5b7a8128e1d1789336fba8d4851afc9e54614dc6899c391792807c9bf7  benchmarks/distributed_faa_bench.py
e6423673ded3154067da92c694650e104e3a1b3c922e16b63b0586683dadeb8f  tests/test_distributed_faa.py
6fcf368bbf988b0d797546ffd10a938f2e002e7f117705673c938db8951cfc89  tests/test_watchdog.py
```

## The 50 primary mode/quantum configurations (all covered; none collapsed)
Q ∈ {256KiB,512KiB,1MiB,2MiB,4MiB}; ring capacity 4 MiB/node; slots_per_node=4MiB/Q
(16/8/4/2/1); uma_direct total-slots parity. **slot_size=Q.**

### 20 existing baseline cells (UNCHANGED prefault_pipeline + prefault_bench.py)
| Q | uma_direct | lazy | serial_madvise | pipeline_madvise |
|---|---|---|---|---|
| 256K | run | run | run | run |
| 512K | run | run | run | run |
| 1M | run | run | run | run |
| 2M | run | run | run | run |
| 4M | run | run | run | run |

### 30 new distributed-FAA cells
| Q | pwrite_lazy | pwrite_serial_madvise | pwrite_pipeline_madvise | mmap_lazy | mmap_serial_madvise | mmap_pipeline_madvise |
|---|---|---|---|---|---|---|
| 256K | run | run | run | run | run | run |
| 512K | run | run | run | run | run | run |
| 1M | run | run | run | run | run | run |
| 2M | run | run | run | run | run | run |
| 4M | run | run | run | run | run | run |

## Local fake-NUMA validation (i9; numa=fake; NOT physical NUMA evidence)
- profile `local-smoke`, all 30 new + 20 baseline, all 5 Q, both methods, all 3
  prep, small input + final-tail + exact-boundary + multi-generation wraparound,
  actual stdin/pipe, **full integrity**, policy-call counts, no dup/gap/overlap,
  clean EOF + reclamation, no hangs/orphans.
- **expected=50, actual=50, valid=50, invalid=0, missing=0.** complete matrix
  manifest `matrix_manifest.json` + `sanitizer_evidence/local_matrix_manifest.json`.
- new impl full-integrity known-answer FNV-1a-64 ordered-stream verified.
- existing baseline regression `test_prefault_pipeline`: 137/137 OK (unchanged).
- new tests: **57/57 OK** (`test_distributed_faa` + `test_watchdog`).
- **Full-integrity test results:** all 30 new full-integrity; ordered checksum
  equality pwrite==mmap; diagnostic explicitly disabled (not claimed passed).

## Per-claimer + prep-helper policy-call evidence
- **faa_claimers == num_nodes**; exactly **one FAA claimer per node**.
- **exactly one successful set_mempolicy() per claimer at init**
  (`set_mempolicy_calls==1`, `mempolicy_errno==0`, effective==MPOL_BIND,
  nodemask bit set); **zero additional in steady-state claim/ingest loop**.
- **prep helper (pipeline): exactly one set_mempolicy at its startup**;
  reported separately; **never claims; never reads stdin**.
- **numa_mbind_calls==0** (no mbind on destination ranges in new path).
- **get_mempolicy readback counted**; full node-local affinity mask; effective
  CPU count; observed CPU; affinity ops; init duration; startup ok/fail.
- **atomic_is_lock_free==true** on tested arch; verified counts in raw JSON.

## FAA + claim-distribution measurements
faa_ops_total; claims_total; claims_canceled_total/after_eof; faa_call_ns;
claims per node; bytes per node; claim min/median/p95/max; first/last claim;
completion imbalance; per-claim log; no missing/overlap/duplicate/out-of-range.
**faa_ops_total == claims_total + claims_canceled_total.**

## PWRITE/MMAP implementation + test results
- pwrite: loop, partial+EINTR, verify count before publish, no shared offset/
  lseek, calls/retries/bytes/time, same memfd, MAP_SHARED retained for MADV +
  placement + consumer; **pwrite updates shared pages; consumer reads exact
  bytes** (tested). mmap: memcpy MAP_SHARED, owning executor, final partial,
  memcpy ops/bytes/time, **checksum not in memcpy timer**. no hidden third
  path. both same geometry/turnstile/etc; ordered checksum equality. 56+ tests.

## Preparation-strategy implementation + test results
lazy; serial (synchronous after claim before input, same policy, no extra
set_mempolicy); pipeline (bounded node-local helper, own affinity+policy,
READY only on success, never claims/stdin, no global manager; bounded queue;
failed/partial never READY; reclaim/quarantine). tested.

## Placement + THP evidence/limitations
move_pages query; bounded; while resident before reclamation; separate
accounting; not after punch; effective policy; per-node residency; off-node +
unknown; query errors; **unavailable/denied=inconclusive not success**
(tested); placement runs not primary throughput unless overhead excluded.
THP actual settings recorded; page size + alignment; nohugepage supported +
comparison prepared; **256K + 2M** placement matrix (rental-extended);
**fake NUMA ≠ physical**; **policy setup ≠ physical page placement**;
**no physical rental; placement conclusions require rented physical NUMA**.

## Sanitizer source checkpoints
see `SANITIZER_EVIDENCE.md` + `sanitizer_evidence/`.
- distributed_faa.c sha256 `21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7`
- **ASan+UBSan+LSan: 0 errors/leaks**; **TSan: 0 races**; strict diagnostics;
  no source changes after checkpoint without rerun. baseline not covered by
  this evidence. Existing Stage0/NUMA regression tests run + pass.

## rental-core exact manifest + counts (prepared, NOT executed)
see `sanitizer_evidence/rental_core_manifest.json`.
- **rental-core total = 670** (500 primary + 50 full-integrity + 120 feeder).
- `--dry-run` prints full matrix + count; mixed invalid → nonzero; raw kept.
## rental-extended exact manifest + counts (prepared, NOT executed)
see `sanitizer_evidence/rental_extended_manifest.json`.
- **rental-extended total = 904** (670 + schedule-sensitivity + THP/placement).
- if not run / resource-limited: preserve manifest + mark incomplete; no drop.

## External timeout smoke results (actual SIGKILL escalation)
see `sanitizer_evidence/watchdog_smoke.log`.
child ignores SIGTERM + blocks on stdin; external `timeout --signal=TERM
--kill-after=2s 3s`; NOT `--foreground`; same process group; NOT
communicate(timeout) alone; **SIGKILL escalation observed; timeout status
recorded; no orphaned descendants.** RENTAL_MATRIX.md watchdog recipe.

## Outstanding limitations + incomplete cells
- **Fake NUMA only.** No physical NUMA evidence; placement/THP/performance
  require the prepared physical rental (not performed).
- rental-core / rental-extended prepared + dry-run verified; **not executed**.
- Local fake-NUMA matrix all valid; no missing cells.
- `get_mempolicy` readback on this kernel verified; on other kernels verify. `MADV_POPULATE_WRITE` semantics kernel-dependent.
- pthread_join reported as elapsed incl. waiting, not pure syscall overhead.
- summed worker-time != wall-clock overlap (both reported).
- Standalone Stage0 ingest/materialization experiment; **not** production
  scanner/worker-pool; no full-stack forkrun benchmark; no production default.
- No sanitizer claim for baseline from new-source evidence.

**No production changes. No merge. No physical rental. No Gate 1.**


## Corrections applied (external review round)
- **rental profiles genuinely executable but opt-in**: `rental-core`/`rental-extended`
  are NOT launched by default; `--dry-run`/`--manifest-only` prints full matrix +
  count; `--execute` explicitly opts in; **no physical rental in this work order**;
  shared execution path; local-smoke always runs. External process-group watchdog
  recipe retained.
- **validation hardening (new + baseline)**: exact requested==received==materialized
  ==published==consumed==total; reject early EOF/short input/truncation; reject any
  feeder `broken_pipe_count`; verify producer delivered all requested bytes; full-
  integrity independent known-answer checksum for requested length; requested
  `nohugepage` must be applied; computed claim-integrity counters.
- **prep-helper in-flight lease**: `slot.prep_inflight` + `cv_prep_done`;
  reclamation **waits for in-flight `MADV_POPULATE_WRITE` to drain before punch/
  free**; cannot punch/free while helper operating; no reuse before lease release;
  placement sampled while lease held + before reclaim; stale generation rechecked;
  deterministic `prep-pause` test seam + ordered-no-loss test; **TSan targeted
  clean**. Failed/partial prep never READY; reclaim/quarantine.
- **NUMA readback**: require effective **nodemask bit for assigned node** set
  (and `mode==policy`); fail closed; `mempolicy-nodemask-wrong` seam test.
- **invalid slot transition**: `slot_checked` no longer re-locks `e->mu` /
  re-enters `engine_fail`; `engine_stop_wake` no longer locks `e->mu`; fails
  closed (atomic + broadcast) **not deadlock**; `inject-invalid-transition` test.
- **claim audit**: `missing_claims`/`overlap_claims`/`duplicate_claims`/
  `out_of_range_claims` **computed** from complete published-claim audit
  (sorted; coverage + dup + range + claim-index alignment); not hardcoded zeros;
  cancellations tracked separately.
- **nohugepage**: requested `MADV_NOHUGEPAGE` not applied → run fails closed;
  campaign cell invalidated.
- **nohugepage_applied** + `nohugepage_rc` recorded.
- **committed executable removed**; closeout changed-file list corrected.

## Sanitizer re-run (post-corrections)
source `distributed_faa.c` sha256 `21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7`.
**ASan+UBSan+LSan 0; TSan 0 (+prep-pause targeted TSan clean).** 64/64 tests.
50/50 local matrix. rental-core 670 + rental-extended 904 dry-run verified.
No source changes after sanitizer checkpoint without rerun.

## WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-FEEDER-ACTUAL-WRITE-VALIDATION-1

### Actual-write validation
Not trusting requested/configured producer size. Continuous schedule:
num_chunks==ceil(S/C); every non-final write==C; final==S%C or C; sum(actual)==S; total_bytes==S; broken_pipe_count==0; len(per_chunk)==num_chunks; per-write evidence OR unambiguous structure; incomplete/inconsistent/missing per-write evidence FAILS; non-continuous validated against schedule's actual expected write sequence. Applied to baseline AND distributed. Requested/configured `continuous_chunk_size==C` still required, not sufficient.

### Regression tests
requested-4M-but-actual-sixteen-256K invalid; requested-256K-but-actual-one-4M invalid; correct 256K + 4M pass; final-partial; missing/incomplete/inconsistent per-write evidence fails; non-continuous; baseline-no-per-write-lengths unambiguous; FULL CAMPAIGN validation path (local-smoke all_valid); plus prior feeder tests. **88/88 total.** 50/50 local matrix.

### Correction commits
- original implementation checkpoint (base + impl): `612942b4ba999f3e003eb1e2afae6d623c5a9698` -> first branch commits (distinct from final corrected HEAD).
- *this branch final corrected HEAD: `git rev-parse HEAD` at closeout (not the original implementation checkpoint above); correction commits include FEEDER-SENSITIVITY-CORRECTION-1 + FEEDER-ACTUAL-WRITE-VALIDATION-1 on top of the original implementation checkpoint.
- commits on top of base include: corrections round; FEEDER-SENSITIVITY-CORRECTION-1; FEEDER-ACTUAL-WRITE-VALIDATION-1; plus closeouts.

### Changed-file list (cumulative vs base; isolated directory only)
```
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/CLOSEOUT.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/FEEDER_SENSITIVITY_CORRECTION.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/Makefile
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/README.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/RENTAL_MATRIX.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/RESULT_SCHEMA.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/SANITIZER_EVIDENCE.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/benchmarks/distributed_faa_bench.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/distributed_faa.c
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/asan_ubsan_lsan.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/local_matrix_manifest.json
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/rental_core_manifest.json
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/rental_extended_manifest.json
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/source_checkpoint.txt
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/tsan.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/watchdog_smoke.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_distributed_faa.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_feeder_sensitivity.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_watchdog.py
```
(this correction adds/modifies only `distributed_faa/benchmarks/distributed_faa_bench.py` + `distributed_faa/tests/test_feeder_sensitivity.py`.)

### Updated hashes (sha256)
- distributed_faa.c (UNCHANGED) `21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7`
- benchmarks/distributed_faa_bench.py `92724c9d3a6586a38a82521def2b551a1e6b497da6eb2f97dcfafce0b9ff690c`
- tests/test_feeder_sensitivity.py `50c4b1acce263570c8367f5696eddd80e45f9e5f22f8f118e78cac24bf82ae96`
- tests/test_distributed_faa.py `ac03e3ed5a8b4668c05fc2fdf5bcb27001d13c100cf26d706cbe129ec4e1490f`
- tests/test_watchdog.py `6fcf368bbf988b0d797546ffd10a938f2e002e7f117705673c938db8951cfc89`
- Makefile `f69e1458c990302f6a84b838c1b7c80cee5f6a30cd951348a9b68bf6b8cb6488`

### Preservation
- prefault_pipeline.c `04d568fce84d76c929b9478abe2605818d0892ec`
- prefault_bench.py `39020d35678e70793f85d4e2e00e8c088e278256`
- distributed_faa.c `21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7`
- no production/frozen; no production integration; no merge; no rental; no Gate 1.

## WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-EXTENDED-SCHEDULE-VALIDATION-CLOSEOUT-1

### Schedule metadata + actual validation
Schedule name, burst size, gap, RNG seed actually used (campaign seed + repetition index), and continuous chunk size are preserved on the distributed run record and passed explicitly into `new_run_valid()` + `actual_write_validation()`. **No default `"continuous"`.** Validator checks actual distributed `per_chunk[].write_len` against the expected schedule sequence generated with the EXACT params (`schedule_chunks` + `random.Random(rng_seed)`). Missing/inconsistent schedule + missing burst/seed/gap metadata invalidates. Applies to continuous, burst-gap, bursty-variable. Missing schedule field no longer silently selects continuous.

### Protected baseline (prefault_bench.py UNCHANGED)
`prefault_bench.py` does not record individual write lengths. **Chosen approach: explicit structural derivation.** For baseline, validate `schedule`, `num_chunks == len(schedule_chunks(...))`, `total_bytes`, `broken_pipe_count==0`, `len(per_chunk)==num_chunks`, `continuous_chunk_size`, `burst_size`, `gap`, `rng_seed=seed+rep`. **Not accepted merely because configured schedule parameters match.** Not claiming direct observation of individual baseline write lengths. `baseline_unobserved_writes=True`. A campaign never reports all-valid while silently omitting required baseline comparisons; non-continuous baseline cells are validated structurally, not skipped silently.

### Partial write-length evidence fails closed
If every `per_chunk` has a write length → validate complete actual sequence. If none → only explicitly supported structural fallback. **If only some have write_len → reject.** Malformed/negative/zero/non-integer write_len rejected. Event count + total + broken-pipe accounting still required. Partial evidence not conflated with baseline's genuinely absent fields.

### Regression tests
Through complete validation path: distributed continuous correct/incorrect; burst-gap actual + changed; bursty-variable correct-seeded + different-seed; missing schedule; missing burst/seed/gap; baseline continuous structural; baseline non-continuous; partial `write_len`; malformed; **reduced mixed campaign w/ non-continuous accurate summary + nonzero**. **98/98 total.** Existing continuous + 50-cell local preserved. rental-core 670 UNCHANGED; rental-extended 904.

### Heads
- Original implementation checkpoint: base `612942b4ba999f3e003eb1e2afae6d623c5a9698` + first branch commits (distinct).
- Corrected HEAD at start of this work order: `55fe4558c4810d95cce80c14c3fbc7ca8d3b3541`.
- **Final corrected HEAD after this commit: `git rev-parse HEAD`.**

### Cumulative changed-file list (vs base; isolated)
```
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/CLOSEOUT.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/FEEDER_SENSITIVITY_CORRECTION.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/Makefile
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/README.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/RENTAL_MATRIX.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/RESULT_SCHEMA.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/SANITIZER_EVIDENCE.md
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/benchmarks/distributed_faa_bench.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/distributed_faa.c
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/asan_ubsan_lsan.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/local_matrix_manifest.json
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/rental_core_manifest.json
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/rental_extended_manifest.json
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/source_checkpoint.txt
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/tsan.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/sanitizer_evidence/watchdog_smoke.log
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_distributed_faa.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_feeder_sensitivity.py
A  stage0/dist_ingest/prefault_pipeline/distributed_faa/tests/test_watchdog.py
```
### Updated hashes
- benchmarks/distributed_faa_bench.py `11eb5276ffd1301a984e63fa7bbdc3dd90aa0387fe5718ee95542b02a21f7324`
- tests/test_feeder_sensitivity.py `9f08397213ef43880fc26170c314bf7b402937bd9d0a9c4195c5bb944ff13369`
- distributed_faa.c UNCHANGED `21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7`
### Preserved
- prefault_pipeline.c `04d568fce84d76c929b9478abe2605818d0892ec`
- prefault_bench.py `39020d35678e70793f85d4e2e00e8c088e278256`
- no production/frozen; no C change; no production integration; no merge; no rental; no Gate 1.

## Correction (external review round): schedule pairing + gap + malformed-evidence + closeout
- **baseline seed pairing**: baseline `--seed args.seed + outer_rep`; baseline `rng_seed = seed + rep`; matches distributed `args.seed + rep`. bursty-variable baseline + distributed paired per repetition. (rental-core continuous unaffected.)
- **per-write gap validation**: recorded `intended_gap_ns` sequence compared with expected schedule `int(gap*1e9)` (no rounding; truncation matching feeders); not just lengths; partial gap evidence rejected; recorded gap == explicit; schedule `gap` not shadowed by loop var. altered-gap rejected.
- **malformed vs absent `write_len`**: `_chunk_write_len_info` -> (present, valid, value); present-but-malformed (string/float/bool/<=0/non-int) rejected; only genuinely-absent eligible for baseline structural fallback; partial rejected; not conflated.
- **closeout**: stale `83a1fd41` removed; original impl checkpoint `612942b4…`; corrected-start `7c4750b8…`; current `git rev-parse HEAD`.
### rental disposition
- **rental-core (670):** continuous-only; schedule-seed/gap/malformed defects don't affect; proceed to independent review (still not executed; no rental/Gate1).
- **rental-extended (904):** schedule-sensitivity cells now structurally validated; **not claimed fully validated/executed**; preserve manifest; independent review; not run here.
### Tests
104/104; reduced bursty-variable 2-rep campaign; altered-gap; partial+malformed; baseline pairing. rental-core 670 unchanged. 50/50 local. No C change; no production/baseline.
