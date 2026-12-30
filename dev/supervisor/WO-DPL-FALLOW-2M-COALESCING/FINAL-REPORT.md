# WO-DPL-FALLOW-2M-COALESCING — Final report

> **Integration addendum (later work order):** This branch was subsequently
> integrated into `WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`,
> and the default physical-Fallow quantum was changed from 4 KiB to **8 MiB**
> (with `FORKRUN_FALLOW_QUANTUM=4K|2M|4M|8M` retained as the per-process
> override). Statements below that “the default remains 4 KiB” and that the
> branch is “not merged” describe the original isolated experiment at the time
> of this report; see `INTEGRATION-8M-DEFAULT.md` in this directory for the
> superseding integration/default record. The benchmark data below was measured
> with 4 KiB as the then-baseline and is not a performance claim for the new
> 8 MiB default.


## 1. Outcome

**WIN for coalesced physical-Fallow reclamation (2 MiB / 4 MiB / 8 MiB), with
2 MiB the preferred policy if a policy is adopted.**

On the canonical 10 GiB DPL discard case (`discard-pylocked-w1-large-dpl-n4-w14-q2M`,
4 logical shards / 14 workers / Q=2 MiB), telemetry-off unprofiled map time
dropped from **1652.6 ms** (baseline; unmodified Phase A baseline 1653.8 ms)
to **1437.7 ms (2M), 1433.0 ms (4M), 1432.2 ms (8M)** — a **13.0–13.3%**
wall-time improvement (~215–220 ms; throughput 6,497 → 7,469–7,497 MB/s). All 50 primary runs passed every report/hash/byte
check. The secondary 10 GiB / 28-worker case improved **7.0–7.4%**
(1622.7 → 1502.4–1509.6 ms). The real-plugin guard (`ml_process_light`, 2 GiB,
with `forkrun.map()` separated from the parent `bytes()+join()` phase) showed
**no material regression**: map-time differences are within run-to-run noise
(1667–1718 ms vs 1702 ms baseline; all ranges overlap), output bytes and
xxh3 match exactly on every run.

Why this is a real win rather than fewer syscalls alone:

- `fallocate(PUNCH_HOLE)` calls fell from ~49,000 (4K) to ~4,700 (2M),
  ~2,460 (4M), ~1,280 (8M), and total time inside `fallocate` fell from
  ~1.60–1.62 s to ~0.89 / 0.66 / 0.38 s.
- `perf record` (3 reps/policy) shows Fallow inclusive samples falling from
  ~11.8% to ~9.2 / 6.6 / 5.9%, Fallow `rwsem_spin_on_owner` samples from
  ~107–116/run to ~78 / 42 / 30/run, and combined Fallow+pwrite rwsem/OSQ
  samples from ~185–193/run to ~144 / 116 / 103/run, while total samples also
  fell (map time fell).
- Kernel THP/shmem counters show 2M-aligned punching eliminated
  `thp_split_page` events in the discard cases (median ~1,380–1,390/run at
  4K → **0** at 2M/4M/8M) and eliminated the corresponding 1 MiB/512 KiB
  folio split counts there. This is measured evidence of fewer large-folio
  splits; it is not a claim that 2 MiB holes necessarily free PMD THPs (see
  §4 and §6).
- Extra residual retention from the Q threshold is explicitly bounded by
  `< Q` bytes (measured max residual: 2,096,192 / 4,193,344 / 8,323,072 bytes
  in primary, i.e. up to Q-1 in the plugin case) and was **not** accompanied
  by higher measured peak backing: sampled peak ingress memfd `st_blocks*512`
  was 393–399 MB for baseline/4K vs 302–310 MB (2M), 254–266 MB (4M), and
  27–29 MB (8M) in primary (global Shmem delta peak corroborated). The
  smaller peak at larger Q is consistent with less rwsem-induced backlog of
  consumed-but-unpunched data; it is reported as measured, not assumed as a
  guarantee.

At the time of this isolated experiment the default remained **4 KiB** when
`FORKRUN_FALLOW_QUANTUM` is unset (except a non-4K-base-page host where the
default fell back to the actual base page to preserve alignment). That default
was changed to **8 MiB** by the subsequent integration WO; see the addendum
above and `INTEGRATION-8M-DEFAULT.md`.

---

## 2. Repository, branch, host, and fixture identity

### 2.1 Git discipline

- Starting integration branch: `WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`
- Verified local and remote HEAD of that branch:
  `04c912ded9fbb6184e5acac4d1110b293c6a30aa` (also recorded in `host.json`)
- New branch: `WO-DPL-FALLOW-2M-COALESCING`
- Clean worktree:
  `/tmp/opencode/worktrees/WO-DPL-FALLOW-2M-COALESCING`
- Dirty active `/mnt/ramdisk/forkrun` was not touched (it was on an older,
  dirty tree, `a1db06a0`).
- Phase A unmodified baseline worktree:
  `/tmp/opencode/worktrees/dpl-bench-baseline` at `04c912de…` (normal build
  `.so`; profiling build `.so` has byte-identical `.text`, see §2.3).
- Implementation/tests/artifacts commit: `d1cf70f909363bd7825494b3b423ed6193f16301` (contains the
  `forkrun_ring.c` change, focused tests/probe, harness, raw results,
  summaries, SVGs, perf reports, manifest, and this report). A report-only
  metadata addendum commit follows to record this SHA; the branch tip
  `HEAD == origin/WO-DPL-FALLOW-2M-COALESCING` was verified after explicit
  push. The branch was not merged.

### 2.2 Host, compiler, kernel, page/THP settings (`host.json`)

| item | value |
|---|---|
| CPU | Intel(R) Core(TM) i9-7940X CPU @ 3.10GHz, 14 cores / 28 threads, 1 socket |
| NUMA | `numa=fake=4`; 4 logical nodes, each CPU set 0–27 (fake NUMA, single physical socket) |
| Kernel | `7.1.10-200.numa_emu.fc44.x86_64` (Fedora 44) |
| `getconf PAGESIZE` / `sysconf(_SC_PAGESIZE)` | 4096 |
| Compiler | gcc 16.2.1 20261029 (Red Hat 16.2.1-3) |
| Python | 3.14.10 |
| perf | 7.3.8-200.fc44.x86_64, `perf_event_paranoid=1` |
| FlameGraph | `/mnt/ramdisk/FlameGraph` @ `41fee1f99f9276008b7cd112fca19dc3ea84ac32` (unmodified) |
| THP global `enabled` | `[always] madvise never` |
| THP global `shmem_enabled` | `[always] within_size advise never deny force` |
| `hpage_pmd_size` | 2097152 (2 MiB) |
| Per-size THP | `hugepages-2048kB`: `enabled=always [inherit] madvise never`, `shmem_enabled=always [inherit] within_size advise never`; other sub-PMD sizes report `enabled=always inherit madvise [never]`, `shmem_enabled=always inherit within_size advise [never]` in sysfs. Counter deltas still show 1 MiB / 512 KiB shmem folio activity (recorded raw; not relied on for correctness). |

No global THP/kernel setting was changed.

### 2.3 Fixtures (`fixtures.json`)

| fixture | bytes | xxh3_128 (verified) | sha256 |
|---|---:|---|---|
| `/dev/shm/g8-bench-inputs/W1-large.bin` | 10,737,418,240 (10 GiB; 16-byte records `l%014d\n`, 671,088,640 records) | `c8472ff045b0da8a7c698c56181dc9ca` (matches expected) | `083420ae7ddbe730a6b5da0423d6395176fc4098e9c0c2a59f7100cc3e29b2d6` |
| `/dev/shm/g8-bench-inputs/ML-LIGHT-p2g.bin` | 2,147,483,648 (2 GiB; variable-length JSONL; plugin output 1,417,026,827 B, xxh3 `8456a29e4b856fc9c69d4d9f501b7fb6`) | `159712659f19b08de5ee8b4824888e55` (matches expected) | `c42170acdadd67fe862b69ee7e1fb3e6375bc7e7956f1a48548fd8c6fef7ee2d` |

Builds:

- Baseline profiling build: `CFLAGS='-O1 -fPIC -Wall -Wextra -g' make -f Makefile.substrate python-substrate`
  in the baseline worktree; saved `baseline/libforkrun_python.baseline.so`
  (sha256 `2db1df20…`, `.text` sha256 `e42ff6e3…`). The normal build in
  `/tmp/opencode/worktrees/dpl-bench-baseline` had the identical `.text` hash
  (`e42ff6e3…`), so Phase A normal-build unprofiled numbers and Phase C
  profiling-build numbers share identical engine codegen for the baseline.
- Candidate profiling build: same command in the candidate worktree; saved
  `candidate/libforkrun_python.candidate.so` (sha256
  `02f0a3020546bdef02fbbc1ae50cc7cdfa6c987c007ff784933492f93f1d1cf9`,
  `.text` sha256 `4fc18c26e468c2f0abaf87a0dd9a00e4522477a6425a21ec49733081cf7f0bee`).
- ASAN+UBSAN substrate built separately with
  `-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined`; see
  `host.json` and `logs/asan-test-fallow.log`.

---

## 3. Exact source change and scope

### 3.1 Diff

The entire tracked source change is in **`forkrun_ring.c`** only, all within
`ring_fallow_phys_main()` and new file-local helpers immediately above it
(+-244 lines; `forkrun_ring.c.diff` is committed alongside this report).
No other tracked source file was modified.

Changed/added in `forkrun_ring.c`:

1. **Quantum selector**, parsed once at `ring_fallow_phys_main()` startup:
   - environment variable `FORKRUN_FALLOW_QUANTUM`, resolved via
     `get_string_value()` with `getenv()` fallback (so it works in the Python
     substrate where `get_string_value` is a stub, and in Bash if exported);
   - exact tokens `4K` (4096), `2M` (2,097,152), `4M` (4,194,304), `8M`
     (8,388,608); all are binary units;
   - unset (`NULL`) preserves legacy 4096 on 4 KiB-base-page hosts; if 4096
     is not a positive multiple of the runtime base page, the default uses
     the base page size so the alignment invariant still holds;
   - explicitly set empty string (`FORKRUN_FALLOW_QUANTUM=""`) is rejected as
     malformed (clear stderr error, `EXECUTION_FAILURE` before
     `fallow_active` is set);
   - malformed/unsupported tokens (e.g. `0`, `4k`, `4096`, `2MB`, `16M`,
     `-1`, trailing space, huge numeric overflow strings) are rejected with a
     clear `FORKRUN_FALLOW_QUANTUM=...` error;
   - runtime base page comes from `sysconf(_SC_PAGESIZE)`, must be positive;
   - selected quantum is validated `Q > 0`, `Q >= base_page_size`,
     `Q % base_page_size == 0`; failure returns `EXECUTION_FAILURE` before any
     packet is read.
2. **Quantum-aware contiguous frontier**: the existing `limit` computation
   and interval heap are unchanged; the candidate punch frontier is now
   `aligned = floor(limit / Q) * Q` (overflow-safe uint64 arithmetic; all
   values validated to fit signed `off_t`). A punch is attempted only when
   `aligned > last_punched`; the call is still the existing
   `fallocate_punch_checked(fd_file, last_punched, aligned - last_punched,
   &_punch_fails, "ring_fallow_phys_main")`, and `last_punched = aligned`
   only when it returns 0. Its retry/warn-once-per-streak behavior is
   untouched.
3. **Malformed `PhysPacket` fail-closed**: `off`/`len` packets whose range
   does not fit signed `off_t` (`off > INT64_MAX`, `len > INT64_MAX`, or
   `off + len > INT64_MAX`) are rejected with a clear error and the Fallow
   process returns `EXECUTION_FAILURE`; truncated trailing bytes after pipe
   EOF are likewise rejected. This prevents signed cast overflow into
   `off_t` and matches WO §9.2 (“fail closed on malformed packet
   sequences”).
4. **Opt-in per-process telemetry** in `struct fr_fallow_phys_telemetry`,
   written once at Fallow exit as JSON `forkrun_fallow_phys_telemetry_v1` to
   the path in `FORKRUN_FALLOW_TELEMETRY`. It is disabled (no file opens,
   no atomics, no clock calls) unless the path variable is non-empty. Fields:
   `quantum`, `base_page_size`, `ack_packets`, `malformed_packets`,
   `punch_attempts`, `punch_success`, `punch_failures`, `retry_attempts`,
   `bytes_punched`, `punch_min_len`, `punch_max_len`, `punch_mean_len`,
   `punch_time_ns`, `punch_max_ns`, `max_gap_observed`, `max_punch_gap`,
   `max_gap_after_punch`, `max_quantum_residual`, `final_limit`,
   `final_last_punched`, `final_residual_tail`, `exit_clean`,
   `final_read_result`.
   - `max_gap_observed` = max `limit - last_punched` over contiguous ack
     steps (before the punch decision); `max_punch_gap` = same immediately
     before an actual punch attempt; `max_gap_after_punch` = same after the
     punch decision (residual/retention); `max_quantum_residual` = max
     `limit % Q`.
   - timing (`clock_gettime(CLOCK_MONOTONIC)`) only around actual punches
     and only when telemetry is enabled.
   - failure/retry counters: `punch_attempts = punch_success +
     punch_failures`; `retry_attempts` counts attempts made after a failed
     prior attempt.

Explicitly unchanged / out of scope, verified by diff and source trace:

- `fallocate_punch_checked()`, `struct PhysPacket`, interval heap,
  `robust_pipe_read`, ack pipe protocol, `g_state->fallow_horizon_bytes`.
- No logical memfd size/offset changes; `FALLOC_FL_KEEP_SIZE | PUNCH_HOLE`
  only; no truncate/remap/shift.
- No final-tail punch was added at EOF (§5).
- Legacy `ring_fallow_main()`, orderer safe-hole-punching, stage0
  `dist_ingest.*`, `frun.bash`, `ring_loadables/*`,
  `distributed_pwrite_lazy.c`, scanner/indexer/worker/output ordering,
  `forkrun_ring.h`, `forkrun_substrate.h`, `substratestubs.c` are untouched.
- Only `forkrun_ring.c` appears in `git diff --name-only` for tracked files;
  new untracked files are the scoped tests/probe, harness, and this WO
  directory.

### 3.2 SSoT review (single-source-of-truth policy)

- **Decisions introduced/modified:** (a) physical-Fallow reclamation quantum
  selection and base-page validation; (b) malformed `PhysPacket` range
  validation/fail-closed; (c) local telemetry gating/counters; (d) Q-aligned
  safe-frontier rounding.
- **Authoritative implementation:** all four are in
  `forkrun_ring.c::ring_fallow_phys_main()` / the new file-local helpers
  immediately above it (`fr_fallow_phys_select_quantum`,
  `fr_fallow_phys_telemetry_write`). The failure/retry decision remains the
  existing single authoritative `fallocate_punch_checked()`; this change
  reuses it rather than duplicating warning/retry logic.
- **Consumers:** Python substrate `fr_py_fallow_phys()` (`python/forkrun/_shim.c`),
  Python frontend NUMA map/stream (`run.py`), and the cleanroom launcher
  (`forkrun_cleanroom.c`), all of which inherit `FORKRUN_FALLOW_QUANTUM` /
  `FORKRUN_FALLOW_TELEMETRY` and call the same `ring_fallow_phys_main`.
- **Duplication avoided:** no second Fallow/quantum implementation was
  created; legacy `ring_fallow_main()` intentionally remains separate per
  WO §12 (source trace confirms the profiled G8 DPL path uses physical
  `fr_py_fallow_phys` → `ring_fallow_phys_main`, not legacy `ring_fallow_main`
  or orderer hole punching). The only similar code is the intentionally
  distinct legacy path that this WO forbids changing.
- **Order:** the malformed-range check precedes `limit` update / heap
  use / punch; `last_punched` advances only after `fallocate_punch_checked`
  returns success; telemetry `retry_attempts` is evaluated before the call
  that may follow a failed attempt. Tests pin these orders (failure-injection
  call log, alignment/frontier, malformed fail-closed).
- **No Python frontend decision logic changed**, so no `ssot_scan`-relevant
  Python duplication was introduced.

---

## 4. Correctness proof and focused test evidence

### 4.1 Invariants

1. **Contiguous consumed prefix only:** the existing `limit` and
   min-heap logic is unchanged. `limit` only grows when a packet's `off` is
   `<= limit` (or when the heap closes a gap at `s <= limit`), and a punch
   covers only `[last_punched, floor(limit/Q)*Q)`. Since
   `floor(limit/Q)*Q <= limit`, no byte beyond the contiguous acknowledged
   frontier is punched. Out-of-order packets with `off > limit` still go into
   the interval heap and cannot trigger or extend a punch until the gap
   closes.
2. **Monotonicity / no advance on failure:** a punch is considered only if
   `aligned > last_punched`; `last_punched = aligned` is executed only on
   `fallocate_punch_checked(...) == 0`. On failure the helper returns `-1`,
   warns once per streak, and leaves `last_punched` unchanged, so the next
   acknowledgment retries the same start offset with the accumulated
   contiguous range.
3. **No overlap / no gap skipping:** every successful punch starts at the
   previous `last_punched` and ends at the new `aligned`; hence successful
   intervals are adjacent and cover exactly `[0, final_last_punched)` (with
   `final_last_punched` a multiple of Q and `<= final_limit`). A failed range
   is never skipped; subsequent successes cover from the old frontier.
4. **Base-page alignment:** `Q` is validated to be a positive multiple of
   the runtime base page `P = sysconf(_SC_PAGESIZE)` (4096 here), and every
   `last_punched`/`aligned` is a multiple of Q; therefore every punch offset
   and length is a multiple of P. `off_t` cast is safe because packets are
   rejected unless `off + len <= INT64_MAX` and `limit` never exceeds that.
5. **Logical coordinate stability:** only `fallocate(... PUNCH_HOLE |
   KEEP_SIZE ...)` is used; no truncate/remap/offset shift; memfd `st_size`
   unchanged.
6. **Bounded retention:** `limit - last_punched` after a successful punch at
   an ack step is `limit % Q < Q`; between ack packets the frontier can be
   delayed by the existing safe-frontier backlog (recorded separately as
   `max_gap_observed`). Q adds at most `Q - P` bytes of extra retained
   consumed prefix relative to the 4 KiB baseline at any instant. No final
   tail flush is added (§5).
7. **Failure/retry behavior preserved:** `fallocate_punch_checked` is
   unchanged; warning suppression is once per consecutive failure streak and
   resets on success (verified by `test_failed_punch_retry_and_no_skip`,
   including two consecutive failures → one warning, and retry from the same
   offset with the accumulated length).

### 4.2 Focused tests

`python/tests/test_fallow_quantum.py` (12 tests; test-only LD_PRELOAD probe
`python/tests/plugins/fallow_probe.c` logs every actual
`fallocate`/`fallocate64` PUNCH_HOLE call and can inject ENOSPC):

- `test_default_and_valid_policy_tokens`: unset/4K/2M/4M/8M accepted;
  telemetry reports expected quantum/base page; no punch on empty input.
- `test_invalid_quantum_rejected_clearly`: `""`, `0`, `4k`, `4096`, `2MB`,
  `16M`, `-1`, `2M `, overflow string, `2Mx` all fail before any syscall and
  without a telemetry file.
- `test_base_page_validation_and_default_on_non_4k_page`: fake
  `sysconf(_SC_PAGESIZE)=65536`; explicit `4K` is rejected as not a positive
  multiple of base page 65536; explicit `2M` accepted with alignment;
  unset default uses 65536 (not 4096) to preserve base-page alignment.
- `test_boundary_alignment_and_thresholds`: for each policy, sizes
  0, 4095, 4096, 4097, Q−4096, Q−1, Q, Q+4096, 2Q+4096, 2Q+Q/2; asserts
  every punch offset/length is base-page and Q aligned, within frontier, and
  final residual tail reported; no punch for `aligned == 0`.
- `test_multi_packet_threshold_and_coalescing`: packets crossing multiple Q
  thresholds coalesce into one contiguous punch where frontier advances by
  multiple Q; verifies min/max/mean length, gap fields, residual fields.
- `test_out_of_order_overlap_duplicate_and_gap_close`: out-of-order, overlap,
  duplicate, and gap-closing sequences; punches occur only in contiguous
  order; gap close triggers one larger punch; exact call log asserted.
- `test_gap_never_closed_at_eof_no_unsafe_punch`: an out-of-order range with
  an unclosed gap produces zero punches and zero limit advance at EOF.
- `test_failed_punch_retry_and_no_skip`: injected failures for 4K/2M; first
  failed call leaves `last_punched` unchanged; retry starts at same offset
  with accumulated length; all-fail leaves `final_last_punched=0`; warning
  count exactly 1 for a consecutive failure streak.
- `test_data_safety_residual_tail_and_backing_drop`: real written memfd;
  reads verify punched range is zeros, residual tail and untouched regions
  keep exact pattern; `st_size` unchanged; backing `st_blocks*512` drops by
  at least bytes punched.
- `test_telemetry_off_creates_no_file`: telemetry disabled creates no file.
- `test_malformed_packet_fails_closed`: out-of-`off_t` packet rejected with
  failure and zero punches; truncated trailing bytes after a valid packet
  fail closed after processing only the valid prefix (no unsafe extra
  punch); `exit_clean=0`.
- `TestFallowEndToEnd.test_policy_exactness_and_telemetry`: for all four
  policies, real `forkrun.map(...)` (nodes="@2", workers=4, order="index",
  dpl=True, dpl_q="2097152") over a **21,000,000-byte** file (not a 4K
  multiple; > several 2M/4M/8M quanta): exact output bytes, DPL report
  totals/failed=0, telemetry quantum/base page, zero punch failures,
  `exit_clean=1`, final limit/last_punched/residual-tail match
  `size`, `floor(size/Q)*Q`, `size % Q`.

Run results:

- `TMPDIR=/tmp/opencode/tmp-fallow-test python3 -m unittest -q test_fallow_quantum`
  → **Ran 12 tests … OK** (`logs/` and summary; also included in final 303-test
  run).
- Under ASAN+UBSAN (`FORKRUN_LIB=/tmp/opencode/asan_substrate.so
  LD_PRELOAD=libasan.so.8 ASAN_OPTIONS=detect_leaks=0:abort_on_error=1
  UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 PYTHONMALLOC=malloc`):
  **Ran 12 tests in 12.431 s — OK** (`logs/asan-test-fallow.log`).
- Final relevant regression suite: 303 tests, **OK (skipped=6)** in
  193.5 s (`logs/final-relevant-tests.log`), covering
  `test_fallow_quantum`, all `test_dpl_*` suites, `test_numa*` suites,
  `test_cleanroom_numa`, abort/orderer/helper-death/ingest-death/scanner
  ownership, `test_shim_abi`, `test_fd_scrub`, `test_numpy_ub`, `test_rss`,
  `test_fault`, `test_reactor`, `test_spawn`. Earlier focused logs (114 and
  118 tests OK) are retained in `logs/` as well.

---

## 5. EOF and final-tail handling

Protocol trace (current source):

- `run.py::_numa_fork_pipeline` creates `fallow_r, fallow_w`, forks the
  Fallow child calling `fr_py_fallow_phys(fallow_r, memfd)`, closes
  `fallow_r` in the parent, and returns `fallow_w` as a spare; the parent
  keeps the spare open and hands `fallow_w` to `ReactorState`/workers.
- Each worker’s ack path (`_shim.c::fr_py_ack_core` / `fr_py_complete`)
  writes a `PhysPacket` on `fallow_w` only after the batch's consumption is
  committed. On normal map completion the reactor joins/exits workers, then
  the parent closes its spare `fallow_w` (`run.py` teardown); all duplicate
  write ends in children are closed on exit, so Fallow’s `robust_pipe_read`
  returns 0 (clean EOF) only after all worker write ends are gone. On
  error/abort paths the spare is also closed and workers may be killed;
  Fallow may observe EOF (`n_read == 0`) there too, or an error/EOF on pipe
  closure; `n_read < 0` still calls `pull_fire_alarm()` as before.
  The cleanroom launcher follows the same shape (`forkrun_cleanroom.c`:
  `spare_fall` passed to workers and closed on teardown; Fallow joined in
  helper teardown).
- **No final-tail punch is added at EOF.** At `n_read <= 0`, the loop exits
  as in baseline; `last_punched` remains at the last successful Q-aligned
  frontier. Therefore a final consumed tail of `limit % Q` bytes (`< Q`) is
  left allocated until the parent closes the ingress memfd (the memfd is
  freed when the run ends). This matches baseline, which also never punches
  a final sub-4 KiB tail: baseline keeps `< 4096` bytes; a Q policy keeps
  `< Q` bytes (at most `Q - P` more than baseline).
- Why no EOF flush: EOF is not by itself proof of “all workers cleanly
  completed vs abort” in every path (both can close the pipe / end Fallow
  with `n_read == 0`); WO §6 required tracing/proof before adding any final
  base-page-aligned cleanup variant. No such variant was implemented or
  evaluated. Keeping the residual tail is safe and bounded, and the memfd is
  closed at end of run.
- Telemetry reports this explicitly: `final_limit`, `final_last_punched`,
  `final_residual_tail`, `exit_clean`, `final_read_result`. All benchmark
  inputs (10 GiB and 2 GiB) are exact multiples of 2M/4M/8M, so
  `final_residual_tail = 0` and `exit_clean = 1` on every benchmark run;
  non-multiple sizes below/equal/above Q are covered by the focused tests
  (e.g. 2M policy: 2M−1 → punch 0 / tail 2M−1; 2M → punch 2M / tail 0;
  2M+4096 → punch 2M / tail 4096; 2M+1MiB → punch 2M / tail 1MiB) and by
  the 21,000,000-byte E2E test across all policies.

---

## 6. Memory, page-size, and THP measurements

### 6.1 Methods and limitations

- **Memfd backing estimate:** the benchmark monitor (`fallow_bench.py::Monitor`)
  samples the driver process's `/proc/<pid>/fd` every ~20 ms and sums
  `st_blocks * 512` for open `memfd:*` links, deduplicated by inode; ingress
  memfd reported separately from all memfds (output memfds in plugin runs
  dominate `all_memfd`). On this kernel `st_blocks*512` was independently
  validated: write 16 MiB memfd → 16 MiB; 4 KiB punch → −4 KiB; 2 MiB punch
  → −2 MiB. This is an **allocated shmem backing estimate**, not process
  RSS; 20 ms sampling is a lower bound on instantaneous peaks (sub-20 ms
  transients may be missed). The exact in-process `max_gap_after_punch` and
  `max_quantum_residual` from Fallow telemetry are unsampled and give the
  precise consumed-prefix residual bound.
- **Cross-check:** `/proc/meminfo` `Shmem` sampled at the same ~20 ms cadence
  gives global peak delta (system-wide, includes any other shmem activity;
  machine otherwise idle during runs), and `ShmemPmdMapped` peak; both track
  the same direction. THP/shmem allocator counters from
  `/sys/kernel/mm/transparent_hugepage/hugepages-*/stats/*` and
  `/proc/vmstat` were snapshotted before/after each run (system-wide deltas).
  No global THP setting was modified.
- `st_blocks` and THP counters are reported as **raw measurements**, not as
  proof that a specific 2 MiB hole reclaimed a PMD THP.

### 6.2 Page/THP counter deltas (median per run; full per-arm table in `analysis-tables.md`)

Primary 10 GiB / n4 / w14 (median over 5 telemetry-off reps; telemetry-on
reps show the same medians to rounding):

| policy | `thp_split_page` | 2M `shmem_alloc` | 2M `shmem_fallback` | 2M `split` | 1M `shmem_alloc` | 1M `shmem_fallback` | 1M `split` | 512K `split` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline (4K default) | 1391 | 2825 | 2343 | 1391 | 2497 | 2182 | 2347 | 4728 |
| 4K explicit | 1381 | 2815 | 2337 | 1381 | 2455 | 2296 | 2401 | 4834 |
| 2M | **0** | 2630 | 2519 | **0** | 4466 | 256 | **0** | **0** |
| 4M | **0** | 3349 | 1800 | **0** | 2638 | 640 | **0** | **0** |
| 8M | **0** | 2946 | 2218 | **0** | 3119 | 19 | **0** | **0** |

- In primary and secondary discard cases, all 2M/4M/8M runs had
  `hugepages-2048kB.split=0`, `thp_split_page=0`, and zero 1M/512K split
  deltas, whereas baseline/4K had ~1.3–1.4k 2M splits/run, ~1.7–2.4k 1M
  splits/run, ~3.1–4.8k 512K splits/run. The plugin case also had
  `2M.split`/`thp_split_page` → 0 (baseline ~245–411/run → 0), but retained
  ~1.35–1.6k 1M and ~1.3–1.7k 512K split deltas across all policies
  (consistent with other shmem activity/output memfds; raw per-arm numbers
  in `analysis-tables.md`). This is consistent with aligned 2M/4M/8M
  punches avoiding partial large-folio splits on ingress; it does not
  establish THP-only causality for the speedup.
- `shmem_alloc` / `shmem_fallback` for 2 MiB remain active at every policy
  (e.g., primary median ~2.6–3.3k alloc / ~1.8–2.5k fallback), so actual
  folio shapes still vary; no correctness assumption depends on them.

### 6.3 Retained-memory bound and observed peak backing

- **Exact worst-case extra retention from the threshold** (consumed bytes
  not yet punched): `< Q` bytes total residual (`limit % Q`), i.e. at most
  `Q - 1`; relative to the baseline 4 KiB residual at the same frontier, at
  most `Q - 4096` bytes: **2,093,056 B (2 MiB), 4,192,256 B (4 MiB),
  8,384,512 B (8 MiB)**. Measured unsampled maxima over all runs:
  - primary: `max_quantum_residual` = 2,096,192 (2M), 4,193,344 (4M),
    8,323,072 (8M); `max_gap_after_punch` same values; baseline/4K 4,032.
  - secondary: same maxima (2M 2,096,192; 4M 4,193,344; 8M 8,323,072).
  - plugin: 2M 2,097,151, 4M 4,194,303, 8M 8,388,607 (Q−1).
  - `final_residual_tail = 0` on all benchmark runs (inputs are Q multiples);
    non-multiple fixtures verified in tests (§4/§5).
- **Observed safe-frontier backlog** (`max_gap_observed`, exact inside
  Fallow; includes unconsumed-to-acked backlog while Fallow waits on
  `fallocate`): primary median [range] = 121.7 MB [107.9–159.3] baseline,
  142.7 MB [123.5–159.4] 4K, 79.7 MB [50.7–151.3] 2M, 70.5 MB [36.1–134.5]
  4M, 21.0 MB [14.7–48.2] 8M. Secondary: 215.0 MB baseline / 202.1 MB 4K
  → 109.0 / 25.2 / 27.4 MB. Plugin: ~23–26 MB across policies. Thus larger Q
  did not increase observed retained gap on these workloads; the baseline
  had far more consumed-but-unpunched backlog from rwsem contention.
- **Observed peak ingress memfd backing** (20 ms sampled `st_blocks*512`):
  primary telemetry-off medians 393.2 MB baseline, 399.0 MB 4K, **302.0 MB
  2M, 266.3 MB 4M, 27.3 MB 8M**; secondary 399.6 / 407.4 → **299.9 / 118.0 /
  41.9 MB**; plugin 377.8 / 391.7 → **159.4 / 163.6 / 165.7 MB**. Global
  `Shmem` delta peak corroborated (primary ~470/456 MB baseline/4K →
  ~331/310/86 MB for 2M/4M/8M; plugin ~2,800 MB global includes output
  memfd ~1.4 GiB + ingress; ingress-specific numbers above distinguish it).
  `ShmemPmdMapped` peak was ~78–100 MB across arms (not higher for Q
  policies). Larger Q therefore reduced measured peak backing in this
  workload (fewer serialized lock waits/backlog); the hard per-threshold
  extra-retention bound remains `< Q`.

---

## 7. Phase A — unmodified baseline (before the source change)

Commands are listed in §10. Raw files: `results/phaseA_baseline_*.jsonl`;
perf data in private artifacts and manifest.

| case | n | valid | map-only ms median [range] | throughput MB/s [range] | wall s | join ms | ingress peak MB |
|---|---:|---|---|---|---|---|---|
| primary-discard-n4-w14 | 5 | true | 1653.81 [1645.43–1671.88] | 6492 [6422–6526] | 1.714 [1.702–1.735] | 0.00 | 397.3 |
| real-plugin-n4-w14 | 5 | true | 1713.12 [1662.11–1734.92] | 1254 [1238–1292] | 3.418 [3.380–3.521] | 1232.88 | 424.3 |

Perf stat/record for Phase A baseline:

- Primary `perf stat -r 5` (selected events): cycles 38.02e9, instructions
  20.35e9, task-clock 10.27 s CPU, elapsed 1.739 s (cycles multiplexed
  ~66.8%, instructions ~83.2%); `-d`: cpu-cycles 37.76e9, instructions
  20.20e9, task-clock 10.22 s, L1-dcache-load-misses 1.675e9, LLC-loads
  276.8e6, elapsed 1.726 s (cycles ~37.5% enabled). Raw logs:
  `logs/phaseA/phaseA_stat_{selected,d}.log`, JSONL in `results/`.
- Primary `perf record` 3 reps: maps 1645–1671 ms (record vs unprofiled
  baseline map median ~1654 ms, overhead ~−0.45% here / within noise),
  24.2–25.3 MB `perf.data` per rep; aggregate flamegraph
  `flamegraphs/phaseA-primary-baseline.cpu.svg`; raw profiles in private
  manifest. Profile attribution (mean of 3 reps): total 1421 samples; Fallow
  inclusive 166.7 samples (11.74%), Fallow `rwsem_spin_on_owner` 109.3
  (mean 7.7%), pwrite rwsem 25.0, Fallow `osq_lock` 13.0, pwrite
  `osq_lock` 48.3; combined Fallow+pwrite rwsem/OSQ 195.7 samples
  (13.76% mean); `shmem_fallocate` inclusive 163.0 (11.48%); pwrite path
  16.40%; read path 22.06%. This reproduces the native-perf campaign’s
  baseline contention observation.
- Real-plugin Phase A baseline: `perf stat -r 5` selected events recorded;
  `perf record` 1 rep (77 KB text profile, 50.9 MB `perf.data`), aggregate
  SVG `flamegraphs/phaseA-plugin-baseline.cpu.svg`; map median 1725.75 ms
  in perf stat, join separated in unprofiled run (~1233 ms). Only 1 perf
  record rep for plugin (baseline-only Phase A requirement; primary had 3).

---

## 8. Phase C — benchmark results

### 8.1 Unprofiled per-policy matrix (telemetry-off arms; primary decision data)

All 50 primary + 50 secondary + 50 plugin matrix runs validated
(`valid=true`, report fields/totals, output byte count/digest; every run
`punch_failures=0`, `retry_attempts=0`, `exit_clean=1`). `map` is
`forkrun.map()` only; parent `bytes()+join()` is split out separately for the
plugin case. Telemetry-on arms are listed in `analysis-tables.md`; their
medians are within ~0–1.7% of off arms (see §9).

| case | policy | map ms median [range] | delta vs baseline | throughput MB/s median | wall s | join ms |
|---|---|---:|---:|---:|---:|---:|
| primary n4/w14 | baseline (unset=4K) | 1652.56 [1632.57–1682.13] | — | 6497 | 1.709 | 0.00 |
| primary | 4K | 1651.04 [1634.89–1652.62] | −0.09% | 6503 | 1.711 | 0.00 |
| primary | 2M | **1437.67 [1429.39–1485.03]** | **−13.00%** | **7469** | **1.499** | 0.01 |
| primary | 4M | **1432.99 [1420.42–1462.70]** | **−13.29%** | **7493** | **1.493** | 0.01 |
| primary | 8M | **1432.16 [1428.21–1471.79]** | **−13.34%** | **7497** | **1.490** | 0.01 |
| secondary n4/w28 | baseline | 1622.67 [1619.93–1663.30] | — | 6617 | 1.683 | 0.00 |
| secondary | 4K | 1625.86 [1616.58–1651.36] | +0.20% | 6604 | 1.685 | 0.00 |
| secondary | 2M | **1508.26 [1500.02–1509.60]** | **−7.05%** | **7119** | **1.570** | 0.00 |
| secondary | 4M | **1502.37 [1490.45–1535.85]** | **−7.41%** | **7147** | **1.563** | 0.01 |
| secondary | 8M | **1509.59 [1477.79–1517.67]** | **−6.97%** | **7113** | **1.569** | 0.00 |
| plugin n4/w14 | baseline | 1701.90 [1692.86–1810.75] | — | 1262 | 3.421 | 1162.28 |
| plugin | 4K | 1718.40 [1680.88–1740.01] | +0.97% | 1250 | 3.419 | 1218.46 |
| plugin | 2M | 1713.78 [1662.38–1719.29] | +0.70% | 1253 | 3.354 | 1161.96 |
| plugin | 4M | 1699.28 [1663.54–1723.16] | −0.15% | 1264 | 3.405 | 1228.19 |
| plugin | 8M | 1667.39 [1647.91–1753.15] | −2.03% | 1288 | 3.356 | 1169.41 |

- **Noise/regression threshold:** baseline control spread (max−min) is
  ~1.6–3.0% of median on primary (Phase A 1.6%, candidate baseline 3.0%,
  4K 1.1%), ~2.7% secondary, ~5–7% plugin (baseline 118 ms range / 1702 ms
  = 6.9%). Primary/secondary Q gains (13%, 7%) are clearly outside observed
  control variation and all individual Q runs beat all control runs on
  primary/secondary. Plugin differences are within spread and overlapping
  ranges; no material regression. The join-phase variation (~1160–1230 ms)
  is parent byte materialization, independent of Fallow policy; map phase
  is reported separately.
- Telemetry-on arms (full table in `analysis-tables.md`) show the same
  ordering: primary 2M 1444.32, 4M 1456.71, 8M 1447.22 ms; secondary 2M
  1497.34, 4M 1511.95, 8M 1502.76 ms; plugin 2M 1670.74, 4M 1653.31, 8M
  1709.88 ms (all still within noise).
- Phase A unmodified baseline map median 1653.81 ms is within 1.3 ms of the
  candidate unset baseline 1652.56 ms and 4K explicit 1651.04 ms; the small
  startup selector/telemetry-disabled check does not move throughput.

### 8.2 Fallow telemetry (telemetry-on arms; primary medians [range])

Full data for all three cases in `analysis-tables.md` §2 / `summary.json`.
Primary rows:

| policy | Q | acks | punch calls | fail/retry | bytes punched | min / mean / max len | total fallocate ns | max single ns | max gap observed (B) | max post-punch gap (B) | max Q residual (B) | final tail |
|---|---:|---:|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|
| baseline | 4096 | 164122 | 47536 [45540–50020] | 0/0 | 10,737,418,240 | 4096 / 225,880 / 121,700,352 | 1.598e9 | 5.83e6 | 121,700,352 [107,872,256–159,252,480] | 4032 | 4032 | 0 |
| 4K | 4096 | 164403 | 49066 [45884–52576] | 0/0 | 10,737,418,240 | 4096 / 218,836 / 142,671,872 | 1.619e9 | 5.93e6 | 142,671,872 [123,535,360–159,449,088] | 4032 | 4032 | 0 |
| 2M | 2,097,152 | 164403 | 4727 [4671–4815] | 0/0 | 10,737,418,240 | 2,097,152 / 2,271,508 / 79,691,776 | 8.94e8 | 5.60e6 | 79,691,776 [50,724,864–151,257,088] | 2,096,192 | 2,096,192 | 0 |
| 4M | 4,194,304 | 164403 | 2458 [2424–2491] | 0/0 | 10,737,418,240 | 4,194,304 / 4,368,356 / 67,108,864 | 6.57e8 | 5.53e6 | 70,516,736 [36,110,336–134,545,408] | 4,128,768 | 4,128,768 | 0 |
| 8M | 8,388,608 | 164122 | 1278 [1273–1280] | 0/0 | 10,737,418,240 | 8,388,608 / 8,401,736 / 16,777,216 | 3.78e8 | 5.60e6 | 20,971,520 [14,680,064–48,168,960] | 8,323,072 | 8,323,072 | 0 |

Secondary (n4/w28) key deltas: calls 31,773 (baseline) / 32,176 (4K) →
4,162 (2M) / 2,355 (4M) / 1,274 (8M); total `fallocate` time 1.598/1.610 s →
0.955/0.764/0.450 s; max observed gap 215.0/202.1 MB → 109.0/25.2/27.4 MB;
max Q residual 4,032 / 2,096,192 / 4,193,344 / 8,323,072 B; all failures 0,
retries 0, final tails 0. Plugin (2 GiB): calls 1,153 (baseline) / 975 (4K)
→ 443 / 321 / 226; total fallocate time 0.135/0.128 s → 0.035/0.033/0.029 s;
max gap ~21–26 MB across arms; max Q residual 4,095 → 2,097,151 /
4,194,303 / 8,388,607 B; final tails 0. Means the larger Q policies punch
the exact same total bytes with 10–38× fewer syscalls and substantially less
time waiting in `fallocate`, while retaining at most `< Q` residual bytes.
All benchmark runs have zero punch failures/retries; failure/retry/warning
paths are covered by the injected-failure unit tests.

### 8.3 `perf stat` (mean of 5 runs per perf stat; multiplexing % shown)

Primary selected events (`perf stat -r 5 -e cycles,instructions,branches,
branch-misses,cache-references,cache-misses,task-clock,context-switches,
cpu-migrations,page-faults`; full values/variances in `summary.json` and
raw stderr logs copied into private artifacts):

| policy | elapsed s | cycles (B) | instructions (B) | IPC | task-clock (s CPU) | ctx-sw | cache-misses (M) | cycles enabled | instr enabled |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Phase A baseline | 1.739 | 38.02 | 20.35 | 0.54 | 10.27 | 150,960 | 452.4 | 66.82% | 83.19% |
| baseline | 1.734 | 36.41 | 19.98 | 0.55 | 9.77 | 130,546 | 445.8 | 67.41% | 83.60% |
| 4K | 1.716 | 36.61 | 20.00 | 0.55 | 9.82 | 130,325 | 448.3 | 66.58% | 83.25% |
| 2M | 1.538 | 33.90 | 18.39 | 0.54 | 9.05 | 135,585 | 360.7 | 67.18% | 84.03% |
| 4M | 1.528 | 31.95 | 18.13 | 0.57 | 8.59 | 145,549 | 355.7 | 66.89% | 83.62% |
| 8M | 1.544 | 31.74 | 18.29 | 0.58 | 8.60 | 157,471 | 359.7 | 67.08% | 83.63% |

Primary `-d` (cycles/instructions multiplexed ~37–38% enabled; raw values in
`summary.json`): cpu-cycles baseline 36.61e9 → 2M 34.07e9 / 4M 33.54e9 /
8M 31.82e9; instructions 19.80e9 → 18.52e9 / 18.34e9 / 18.02e9; task-clock
9.86 s → 9.19 / 9.08 / 8.64 s; L1-dcache-load-misses ~1.68e9 → 1.65e9 /
1.65e9 / 1.64e9; LLC-loads ~0.277e9 across arms; elapsed 1.707 s → 1.532 /
1.556 / 1.540 s. Primary cycles/instructions/cache-misses all fall with Q,
consistent with less duplicated kernel work/contention, but cycles are
multiplexed (~67% / 37% enabled) so treat exact percentages as approximate;
the repeatable wall/map result is the deciding metric.

Secondary selected (n4/w28): elapsed 1.700/1.711 s baseline/4K → 1.593/1.606/
1.607 s for 2M/4M/8M; map medians in perf stat 1635.6/1651.0 → 1531.9/1542.1/
1545.3 ms; cycles **increase** 46.15/46.13e9 → 48.66/47.49/47.15e9,
instructions 21.95/22.09e9 → 22.50/22.44/22.34e9, ctx-switches 211.5k/215.5k
→ 282.2k/289.9k/288.7k, while cache-misses fall 471.9/472.7M →
408.3/405.0/406.2M. Thus at 28 workers the Q policies finish faster in wall
time with more aggregate CPU (more overlap/less lock serialization); this is
an observation, not a causal proof.

Plugin selected: elapsed 3.58 s (Phase A baseline), 3.55 s (candidate
baseline), 3.52 s (4K) → 3.47/3.51/3.50 s (2M/4M/8M); cycles ~110.0e9 →
107.9/109.0/108.9e9; instructions ~232e9 unchanged; cache-misses ~320M →
~308M (Q) — all map differences within noise; plugin payload dominates.

Note: `perf stat` runs the workload under the profiler; it is separate from
the unprofiled decision matrix. Selected-event cycles/instructions show their
enabled-time percentages in parentheses; `-d` cycles/instructions were only
~37–38% enabled (perf scaled). Raw stderr logs are preserved in the private
artifacts (manifest) and copies of the logs are under `logs/phaseC/`.

### 8.4 Repeated `perf record` and profile comparison (primary, 3 reps/policy)

Each rep is a full `perf record -F 99 -e cycles --call-graph dwarf,16384
--inherit` run with `perf script` → `stackcollapse-perf.pl` → `flamegraph.pl`
(FlameGraph checkout unmodified). Committed aggregate SVGs:

- `flamegraphs/phaseA-primary-baseline.cpu.svg` (unmodified baseline, 3 reps)
- `flamegraphs/phaseC-primary-baseline.cpu.svg` (candidate default 4K, 3 reps)
- `flamegraphs/phaseC-primary-4K.cpu.svg`
- `flamegraphs/phaseC-primary-2M.cpu.svg`
- `flamegraphs/phaseC-primary-4M.cpu.svg`
- `flamegraphs/phaseC-primary-8M.cpu.svg`
- `flamegraphs/phaseA-plugin-baseline.cpu.svg` (plugin guard baseline record)

Raw `perf.data` (19 files, ~20–51 MB each) and per-rep `perf.script` /
`stacks.folded` stay private under
`/home/anthony/forkrun-fallow-2m-artifacts/04c912de/{perf,phaseC/perf}/`;
`artifacts-manifest.json` lists absolute paths, sizes, and SHA-256s. Per-rep
`perf report --stdio --sort comm,pid,dso,symbol` text files are committed
under `perf-reports/` (`phaseA/`, `phaseC/`).

Attribution below counts samples by full call-chain presence (comm was
`python3` for all forked children, so Fallow is identified by
`ring_fallow_phys_main`/`fr_py_fallow_phys`, pwrite by
`pwrite64`/`shmem_file_write_iter`, read by `shmem_file_read_iter`/
`copy_page_to_iter`). Values are mean [min–max] over 3 reps; full per-rep
table in `analysis-tables.md` §6.

| profile | total samples | Fallow incl. | Fallow rwsem | pwrite rwsem | Fallow OSQ | pwrite OSQ | combined rwsem/OSQ | `shmem_fallocate` incl. | pwrite path | read path |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Phase A baseline (unmodified) | 1421 [1393–1468] | 166.7 (11.74%) | 109.3 | 25.0 | 13.0 | 48.3 | 195.7 (13.76%) | 163.0 (11.48%) | 16.40% | 22.06% |
| candidate baseline | 1387 [1355–1406] | 163.0 (11.75%) | 107.0 | 17.3 | 11.0 | 49.3 | 184.7 (13.31%) | 159.7 (11.51%) | 16.31% | 23.85% |
| candidate 4K | 1471 [1335–1711]* | 172.0 (11.78%) | 116.0 | 28.0 | 10.7 | 38.7 | 193.3 (13.23%) | 168.3 (11.54%) | 16.01% | 23.37% |
| candidate 2M | 1190 [1174–1221] | 109.3 (9.20%) | 78.0 | 20.0 | 11.7 | 34.0 | 143.7 (12.06%) | 97.3 (8.18%) | 17.79% | 23.84% |
| candidate 4M | 1158 [1139–1190] | 76.3 (6.60%) | 42.3 | 23.0 | 14.0 | 37.0 | 116.3 (10.07%) | 63.0 (5.45%) | 18.53% | 22.18% |
| candidate 8M | 1146 [1087–1210] | 67.7 (5.87%) | 30.3 | 25.3 | 12.0 | 35.3 | 103.0 (8.81%) | 47.0 (4.06%) | 17.93% | 25.65% |

\* candidate 4K rep1 was an outlier map/CPU run (1711 total samples,
map 1742 ms); reps 0/2 were 1335/1368. Using reps 0/2 alone combined
rwsem+OSQ would be ~185 samples/run, i.e. baseline-like. The comparison
still shows the Q arms reduce both absolute Fallow wait samples and total
samples.

Interpretation:

- Absolute combined Fallow+pwrite rwsem/OSQ samples drop from ~185–193/run
  at baseline/4K to ~144 (2M), ~116 (4M), ~103 (8M) — about −22%, −37%,
  −44% vs candidate baseline. As a share of all samples the combined
  rwsem/OSQ fraction drops from 13.3–13.8% to 12.1% (2M), 10.1% (4M), 8.8%
  (8M). 2M therefore already removes most of the Fallow-specific rwsem wait
  (Fallow rwsem 107–116 → 78/run, −27–33%; Fallow inclusive 163–172 →
  109/run, −33–37%; `shmem_fallocate` inclusive 160–168 → 97/run), while
  some pwrite/rwsem/OSQ wait remains. 4M/8M reduce the wait further, but
  wall time is flat from 2M onward (~1.432–1.438 s), so the remaining
  wall-time floor is elsewhere (not eliminated by more coalescing).
- Total samples also fall (~14–19% for Q arms vs candidate baseline), so
  both absolute work/wait and sample share move in the right direction; the
  judgement is still based on unprofiled wall time, not sample counts.
- Fallow `rwsem_spin_on_owner` at 2M is still ~6.6% of samples (up to 150 MB
  max observed safe-frontier gap on some runs); this is expected because
  Fallow still shares the inode lock with pwrite, just far less often/long.
- `perf record` map-time overhead vs unprofiled telemetry-off medians:
  baseline −0.45%, 4K +2.21%, 2M +0.29%, 4M +1.76%, 8M +3.03% (single-rep
  medians with run noise; profiled runs are not used as the sole throughput
  result). Raw profiles remain distinct from unprofiled matrix data.

---

## 9. Telemetry and profiling overhead

Telemetry is off by default and has no global atomics; when enabled it uses
per-process stack-local counters and two `clock_gettime` calls per actual
`fallocate` call. Measured on the primary case with interleaved off/on arms:

| policy | main 5-rep off → on (ms) | delta | dedicated 8-rep off → on (ms) | delta |
|---|---:|---:|---:|---:|
| 4K | 1651.04 → 1654.05 | +3.01 ms (+0.18%) | 1646.37 → 1644.93 | −1.44 ms (−0.09%) |
| 2M | 1437.67 → 1444.32 | +6.65 ms (+0.46%) | 1428.96 → 1437.73 | +8.77 ms (+0.61%) |
| 4M | 1432.99 → 1456.71 | +23.72 ms (+1.66%) | 1432.40 → 1440.17 | +7.77 ms (+0.54%) |
| 8M | 1432.16 → 1447.22 | +15.06 ms (+1.05%) | 1452.38 → 1441.85 | −10.53 ms (−0.73%) |

Thus measured telemetry overhead is at most ~0.6% in the dedicated 8-rep
interleaved comparison (within run-to-run noise; the 5-rep main arms show
0.2–1.7% with sign noise). All throughput decisions above use telemetry-off
arms. Perf-record map overhead is ~0–3% (above); perf stat adds ~30–45 ms
map time (~2–3%) and runs under `perf stat -r 5`; neither is used for the
unprofiled headline result.

---

## 10. Exact commands and artifact map

Build (baseline worktree `/tmp/opencode/worktrees/dpl-bench-baseline` at
`04c912de…`, and candidate worktree `/tmp/opencode/worktrees/WO-DPL-FALLOW-2M-COALESCING`):

```bash
CFLAGS='-O1 -fPIC -Wall -Wextra -g' make -f Makefile.substrate python-substrate
```

Focused/regression tests (from candidate repo):

```bash
cd python/tests && TMPDIR=/tmp/opencode/tmp-fallow-test \
  python3 -m unittest -q test_fallow_quantum
# ASAN+UBSAN:
cd python/tests && TMPDIR=/tmp/opencode/tmp-fallow-test \
  FORKRUN_LIB=/tmp/opencode/asan_substrate.so \
  LD_PRELOAD=$(ldconfig -p | grep 'libasan.so' | awk 'NR==1{print $NF}') \
  ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
  UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 PYTHONMALLOC=malloc \
  python3 -m unittest -q test_fallow_quantum
# final relevant suite (303 tests; list in logs/final-relevant-tests.log command):
cd python/tests && TMPDIR=/tmp/opencode/tmp-fallow-test PYTHONPATH=.. \
  python3 -m unittest -q test_fallow_quantum test_dpl_frontend_parity \
  test_dpl_overcommit test_dpl_limit_bash test_dpl_zero_copy \
  test_dpl_zc_fault_injection test_dpl_pipe_resize test_dpl_q_parity \
  test_dpl_q_sentinel test_dpl_scanner_wedge test_dpl_window \
  test_dpl_g6_combined_pressure test_dpl_numa_blind test_numa \
  test_numa_recovery test_numa_ordering_identity test_numa_drain_guard \
  test_numa_indexer_eof_race test_numa_bump test_cleanroom_numa \
  test_abort_reason test_orderer_abort test_helper_death_excuse \
  test_ingest_death_contract test_scanner_death_ownership test_shim_abi \
  test_fd_scrub test_numpy_ub test_rss test_fault test_reactor test_spawn
```

Benchmark/profiling harness commands (from candidate repo; `B=dev/supervisor/WO-DPL-FALLOW-2M-COALESCING`,
`A=/home/anthony/forkrun-fallow-2m-artifacts/04c912de`):

```bash
# Phase A (unmodified baseline repo):
python3 $B/fallow_bench.py matrix --repo /tmp/opencode/worktrees/dpl-bench-baseline \
  --cases primary-discard-n4-w14,real-plugin-n4-w14 --policies baseline \
  --telemetry off --reps 5 --raw-out $B/results/phaseA_baseline_unprofiled.jsonl --truncate
python3 $B/fallow_bench.py stat --repo /tmp/opencode/worktrees/dpl-bench-baseline \
  --case primary-discard-n4-w14 --policy baseline --repeat 5 \
  --stat-mode selected --raw-out $B/results/phaseA_baseline_stat_selected.jsonl --truncate
python3 $B/fallow_bench.py stat --repo /tmp/opencode/worktrees/dpl-bench-baseline \
  --case primary-discard-n4-w14 --policy baseline --repeat 5 \
  --stat-mode d --raw-out $B/results/phaseA_baseline_stat_d.jsonl --truncate
python3 $B/fallow_bench.py stat --repo /tmp/opencode/worktrees/dpl-bench-baseline \
  --case real-plugin-n4-w14 --policy baseline --repeat 5 \
  --stat-mode selected --raw-out $B/results/phaseA_baseline_real_stat_selected.jsonl --truncate
python3 $B/fallow_bench.py record --repo /tmp/opencode/worktrees/dpl-bench-baseline \
  --case primary-discard-n4-w14 --policy baseline --reps 3 \
  --raw-out $B/results/phaseA_baseline_record.jsonl \
  --svgs-dir $B/svgs --reports-dir $B/perf-reports
python3 $B/fallow_bench.py record --repo /tmp/opencode/worktrees/dpl-bench-baseline \
  --case real-plugin-n4-w14 --policy baseline --reps 1 \
  --raw-out $B/results/phaseA_baseline_real_record.jsonl \
  --svgs-dir $B/svgs --reports-dir $B/perf-reports

# Phase C (candidate repo; each case run separately, same command with --cases):
python3 $B/fallow_bench.py --artifacts-root $A/phaseC matrix \
  --repo /tmp/opencode/worktrees/WO-DPL-FALLOW-2M-COALESCING \
  --cases primary-discard-n4-w14 --policies baseline,4K,2M,4M,8M \
  --telemetry both --reps 5 --raw-out $B/results/phaseC_primary_matrix.jsonl --truncate
# (same for secondary-discard-n4-w28 -> phaseC_secondary_matrix.jsonl,
#  real-plugin-n4-w14 -> phaseC_plugin_matrix.jsonl)
python3 $B/fallow_bench.py --artifacts-root $A/phaseC matrix \
  --repo /tmp/opencode/worktrees/WO-DPL-FALLOW-2M-COALESCING \
  --cases primary-discard-n4-w14 --policies 4K,2M,4M,8M \
  --telemetry both --reps 8 --raw-out $B/results/phaseC_telemetry_overhead.jsonl --truncate
# perf stat (for each policy; primary selected and d, secondary selected, plugin selected):
python3 $B/fallow_bench.py --artifacts-root $A/phaseC stat \
  --repo /tmp/opencode/worktrees/WO-DPL-FALLOW-2M-COALESCING \
  --case primary-discard-n4-w14 --policy <P> --repeat 5 \
  --stat-mode selected --raw-out $B/results/phaseC_primary_stat_selected.jsonl
python3 $B/fallow_bench.py --artifacts-root $A/phaseC stat \
  --repo /tmp/opencode/worktrees/WO-DPL-FALLOW-2M-COALESCING \
  --case primary-discard-n4-w14 --policy <P> --repeat 5 \
  --stat-mode d --raw-out $B/results/phaseC_primary_stat_d.jsonl
# secondary/plugin selected: --case secondary-discard-n4-w28 / real-plugin-n4-w14
# perf record (primary, 3 reps/policy):
python3 $B/fallow_bench.py --artifacts-root $A/phaseC record \
  --repo /tmp/opencode/worktrees/WO-DPL-FALLOW-2M-COALESCING \
  --case primary-discard-n4-w14 --policy <P> --reps 3 \
  --raw-out $B/results/phaseC_primary_record.jsonl \
  --svgs-dir $B/svgs-phaseC --reports-dir $B/perf-reports-phaseC
# Analysis:
python3 $B/analyze_results.py
```

Note: the committed Phase A SVG/report names were normalized to
`flamegraphs/phaseA-*.svg` and `perf-reports/phaseA/*.txt`; raw JSONLs retain
the original private artifact paths (`$A/...`), all still present and
manifested. Per-rep SVGs are preserved privately under
`$A/derived/per-rep-svgs/`.

Committed under `dev/supervisor/WO-DPL-FALLOW-2M-COALESCING/`:

- `FINAL-REPORT.md` (this file), `host.json`, `fixtures.json`,
  `cases.json`, `forkrun_ring.c.diff`
- `fallow_bench.py`, `analyze_results.py`, `summary.json`,
  `analysis-tables.md`
- `results/*.jsonl` (raw per-run JSONL for Phase A and Phase C matrix,
  telemetry-overhead, perf stat/record records)
- `logs/` (build logs, focused/ASAN/final test logs, Phase A/C console logs,
  perf stat raw stderr logs)
- `flamegraphs/*.cpu.svg` (aggregate per-policy flamegraphs)
- `perf-reports/{phaseA,phaseC}/*.self.txt` (per-rep `perf report` text)
- `artifacts-manifest.json` (1,208 external/raw artifacts + fixtures:
  absolute path, size, SHA-256; includes every raw `perf.data`)

Private external root:
`/home/anthony/forkrun-fallow-2m-artifacts/04c912de/` (raw `perf.data` under
`perf/` for Phase A and `phaseC/perf/` for Phase C; per-run driver/log data,
plugin build artifacts and derived SVGs/reports also there). Candidate and
baseline `.so` copies are at `candidate/libforkrun_python.candidate.so` and
`baseline/libforkrun_python.baseline.so`.

---

## 11. Decision, limitations, and residual concerns

- **Decision:** Win; 2M achieves essentially all of the primary/secondary
  gain (−13.0% primary, −7.0% secondary), removes ~90% of `fallocate` calls
  and ~45% of `fallocate` time, eliminates the measured 2M THP split storm,
  and has the smallest extra retention bound of the coalescing policies.
  4M/8M give no further wall-time gain on primary (1433/1432 ms vs 1438 ms
  2M) or secondary (1502/1510 vs 1508 ms 2M), while retaining up to 4/8 MiB
  extra consumed prefix and cutting calls further; 2M is therefore the
  preferred opt-in policy if adopted. At the time of this isolated WO the
  default remained legacy 4 KiB and this branch was not merged; the later
  integration WO changed the default to 8 MiB and merged it (see addendum).
- **Memory:** hard extra-retention bound `< Q` (relative to 4K baseline at
  most `Q−4096` B); measured peak backing was lower for Q policies on these
  workloads, with the explicit caveat that the memfd samples are 20 ms
  snapshots of `st_blocks*512` (allocated backing estimate, not RSS) and the
  per-run safe-frontier backlog remains workload/pipeline dependent. No
  unbounded retention mechanism was introduced.
- **THP:** counter deltas support fewer large-folio splits with Q-aligned
  holes (2M `split`/`thp_split_page` → 0 in primary/secondary, 2M split → 0
  in plugin), but 1M/512K splits persist in plugin and 2M alloc/fallback
  counters remain mixed; no claim is made that a 2M punch necessarily frees
  a PMD THP or that THP effects alone explain the gain. Kernel-specific mTHP
  sysfs policy is recorded in `host.json`.
- **Topology:** this host is a single physical socket with `numa=fake=4`;
  real multi-socket NUMA behavior is not tested. The conclusion is for this
  fake-NUMA/integration environment; re-verify on real multi-socket hardware
  before changing any default.
- **Other limitations:** `perf stat` events are multiplexed (reported
  enabled percentages; exact counter ratios are approximate); `perf record`
  profiles only the primary case repeatedly (plugin baseline only one Phase
  A rep); no off-CPU tracing was available (`perf_event_paranoid=1`), so wait
  attribution is from on-CPU spin samples; final-tail flush variant was not
  implemented/evaluated (residual `<Q` remains as documented); failures
  were injected via test LD_PRELOAD (`ENOSPC`), not by filling a real shm
  filesystem; no TSan run was performed (ASAN+UBSAN ran clean on all 12
  focused tests); the legacy `ring_fallow_main` and orderer hole-punch paths
  were intentionally left untouched per WO scope.
- **Protected files:** `git diff --name-only` shows only `forkrun_ring.c`
  tracked change; new files are `python/tests/test_fallow_quantum.py`,
  `python/tests/plugins/fallow_probe.c`, and
  `dev/supervisor/WO-DPL-FALLOW-2M-COALESCING/**`.
- **Branch delivery:** commit + explicit push performed; verify
  `git rev-parse HEAD == git rev-parse origin/WO-DPL-FALLOW-2M-COALESCING`;
  worktree clean; no merge.
