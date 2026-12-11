# Sanitizer evidence — prefault_pipeline (WO-NUMA-PIPELINED-MADV-POPULATE-WRITE-STAGE0)

**Separate from existing dist_ingest evidence. NOT claimed to be covered
by it.** Source `prefault_pipeline.c`. Exact source SHA: **3a2d0c59c3f69919a234e8ac55b36a733734fb17**
(prototype C source at clean committed tree (Corrections-6); sanitizer re-run + 102 tests at this SHA; ASan+UBSan+TSan+LSan clean (incl workers-per-node=2 + concurrent-failure); `git diff <san-SHA> <final> -- prefault_pipeline.c` empty).

## Build (strict diagnostics)
```
make -C stage0/dist_ingest/prefault_pipeline clean
make -C stage0/dist_ingest/prefault_pipeline            # -Wall -Wextra -Wpedantic -Wshadow -Wconversion -std=gnu11
# sanitizer (isolated artifacts; no clobber):
cc -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -o prefault_pipeline-asan prefault_pipeline.c -pthread -fsanitize=address,undefined
cc -O1 -g -fno-omit-frame-pointer -fsanitize=thread -o prefault_pipeline-tsan prefault_pipeline.c -pthread -fsanitize=thread
```

## Results (this environment; exact SHA in CLOSEOUT + `git rev-parse HEAD`)
- **Normal**: build + `python3 -m unittest stage0.dist_ingest.prefault_pipeline.tests.test_prefault_pipeline` → 102 OK.
- **ASan+UBSan** (`-fsanitize=address,undefined`, `ASAN_OPTIONS=detect_leaks=1`, `UBSAN_OPTIONS=halt_on_error=1`): smoke all 3 modes + slot-size/gen paths → rc=0, 0 findings; **LSan smoke clean** (memory freed; no leaks reported — not proof).
- **TSan** (`-fsanitize=thread`, `halt_on_error=1`): all 3 modes → rc=0, 0 `WARNING: ThreadSanitizer`; verified runtime + instrumentation.
- **LSan** attempted; effective on smoke; absence ≠ proof no leaks.
- No sanitizer coverage is claimed for code not present; existing dist_ingest evidence NOT reused.

## Runtime configuration
Linux `memfd_create`, `ftruncate`, `MAP_SHARED`, `MADV_POPULATE_WRITE`, `fallocate(PUNCH_HOLE|KEEP_SIZE)`, `sched_setaffinity`, `SYS_set_mempolicy`, `SYS_mbind`, `SYS_move_pages`, `poll`, `RUSAGE_THREAD`, C11 `_Atomic` + pthread. `MADV_POPULATE_WRITE` kernel support + `PUNCH_HOLE` capability validated at runtime; unsupported => explicit failure (no silent fallback); placement unverified => reported.

## Corrections-6 + Corrections-7 (locking + provenance + bounds)
- **P1 `record_cleanup_error` locking:** single contract `record_cleanup_error_locked` (caller holds `e->mu`) + `record_cleanup_error` wrapper (not held); no self-deadlock in shutdown-prep + injected-stale cleanup; first-cleanup-wins; primary intact; `record_cleanup_error_locked` used at both P1 sites. Timeout regressions.
- **P2 provenance:** `set_thread_policy_node(int,int*)` returns effective policy; reader actual node + own policy; `reader_per_node`; no shared-global last-writer reread; per-worker own recorded CPU+policy; `created/started/valid/finished`.
- **P2 bounded records:** `prep_worker_rec_t*` dynamic sized `num_prep`; no fixed 4096; no `&4095`; checked multiply; `num_prep_started`; `slots_quarantined`; JSON `failed` bool. No ASan OOB; LSan clean.

## WO-NUMA-PREFAULT-UMA-DIRECT-BASELINE (uma_direct)
Sanitizer re-run on modified C source checkpoint `3a2d0c59c3f69919a234e8ac55b36a733734fb17`.
- **ASan+UBSan+LSan clean** on `--mode uma_direct` (no staging, no NUMA ops, direct read) AND `--mode pipeline_madvise` (NUMA unaffected); `detect_leaks=1`. 
- **TSan clean** on `--mode uma_direct`.
- Existing NUMA modes retain previous behavior; 102 tests; no production. `git diff a3d979cd <final> -- prefault_pipeline.c` empty.

## WO-NUMA-PREFAULT-UMA-DIRECT-CORRECTIONS-1
Sanitizer re-run on modified C source checkpoint `3a2d0c59c3f69919a234e8ac55b36a733734fb17`.
- ASan+UBSan+LSan clean `uma_direct`; TSan clean `uma_direct` + `pipeline_madvise`. 102 tests. `git diff 8242cf69 <final> -- prefault_pipeline.c` empty.
- metric semantics corrected; not a new C architecture.

## WO-NUMA-PREFAULT-UMA-DIRECT-CORRECTIONS-2
Sanitizer-tested C source checkpoint `3a2d0c59c3f69919a234e8ac55b36a733734fb17`.
- per-read()-syscall direct-read faults; non-vacuous timing test; campaign `_run_valid` + `all_runs_valid` + summary + nonzero-exit; ASan+UBSan+LSan `uma_direct`, TSan `uma_direct`+`pipeline_madvise`. 102 tests. `git diff 7ef79ef1 <final> -- prefault_pipeline.c` empty.

## WO-NUMA-PREFAULT-UMA-DIRECT-CORRECTIONS-3
Sanitizer-tested C source checkpoint `3a2d0c59c3f69919a234e8ac55b36a733734fb17`.
- read-timer boundary cleanup; no timer non-UMA; per-syscall faults intact; ordering regression. ASan+UBSan+LSan `uma_direct`, TSan `uma_direct`+`pipeline_madvise`. 102 tests. `git diff 3a2d0c59 <final> -- prefault_pipeline.c` empty.

## WO-NUMA-PREFAULT-NODE-LOCAL-CPU-AFFINITY-1
Sanitizer-tested C source checkpoint `f497a4951ea44fcff42e53e82ad1df1d9568fa85`.
- node-local CPU mask; readback verify; ASan+UBSan+LSan + TSan `pipeline_madvise` `workers_per_node=2`. 113 tests. `git diff f497a495 <final> -- prefault_pipeline.c` empty.

## WO-NUMA-PREFAULT-STEADY-STATE-AND-INSTRUMENTATION-COST-1
Sanitizer-tested C source checkpoint `7e963de27aceb5ac9701c2a36da714f2732962c3`.
- integrity mode full/diagnostic; hot-path metrics; ASan+UBSan+LSan `pipeline_madvise` `workers_per_node=1`; TSan; affinity prereq `f497a495` retained. 122 tests. `git diff 7e963de2 <final> -- prefault_pipeline.c` empty.
