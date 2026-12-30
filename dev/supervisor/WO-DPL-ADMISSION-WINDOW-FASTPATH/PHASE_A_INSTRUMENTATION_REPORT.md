# WO3 Phase A — DPL admission-window instrumentation report

**Work order:** `WO3-DPL-Admission-Window-Investigation.md` (Phase A only)
**Branch:** `WO-DPL-ADMISSION-WINDOW-FASTPATH`
**Baseline SHA:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
**Implementation commit:** `32bc4580`
**Status:** Phase A instrumentation delivered; Phase B was subsequently run by
the coordinator — see `PHASE_B_AND_FINAL_REPORT.md`. Outcome A
(instrumentation-only); no fast path implemented.

## 1. Current admission path and effective window

The current equivalent of the historical `fr_dist_wait_window()` is
`fr_dist_wait_window(struct fr_dist_ctx *c, struct fr_dist_node_stat *st)` in
`distributed_pwrite_lazy.c` (textually included by `forkrun_ring.c`).

The existing implementation acquires `c->mu` on every admission attempt,
checks cancellation/failure/abort/EOF/limit terminal conditions under the
mutex, computes the read-ahead window, compares
`next_claim - next_publish` against that window, and on a full window waits
on `c->cv_publish` with 50 ms `CLOCK_MONOTONIC` timed slices. That decision
logic, lock order, condition-variable behaviour, and claim semantics are
unchanged by Phase A.

Re-derived effective window (now single-sourced in
`fr_dist_admission_window()` and used by both the admission decision and the
diagnostic report):

```
L_eff = max(state[0].chunk_buffer_limit, 4)
W_h1  = max(global_num_nodes, 1) * (L_eff + 2)
      + 2 * max(num_nodes, 1) + 4
W     = (claim_window != 0) ? min(W_h1, claim_window) : W_h1
```

- `num_nodes` is the selected ingest-executor count; `global_num_nodes` is
  the logical-shard/global-node index space (reported as `shard_count`).
- `claim_window` is `capacity` for unknown-size sources (default 4096,
  test seam `FR_DIST_TEST_WINDOW`) and `0` for known-size regular files /
  attach paths (absolute indexing).
- `FR_DIST_TEST_CRASHPOINTS`-gated G6 admission tracing was left untouched
  and remains a separate test-only observer.

## 2. Instrumentation switch and output

### Enable/disable

- Environment/shell variable: **`FORKRUN_DPL_ADMISSION_STATS`**
  (`get_string_value` first, then `getenv`).
- Enabled when non-empty and not one of `0`, `false`, `off`, `no`
  (e.g. `1`, `true`, `on`, `yes`).
- Disabled when unset, empty, or `0`/`false`/`off`/`no`.
- Resolved once at DPL entry into `ctx.adm_stats`; never read on the
  admission path. Disabled mode adds no clock reads, no counter stores, no
  global atomics, and emits no new report field (existing report bytes are
  unchanged).

### Output location / schema

Written only into the existing `FORKRUN_NUMA_INGEST_REPORT` JSON file (same
path transport as before: `FORKRUN_NUMA_INGEST_REPORT` shell var / env).
When instrumentation is disabled the field is absent. When enabled the
JSON gains one top-level object while all existing fields remain intact:

```json
{
  "admission_window_stats": {
    "schema": "dpl_admission_window_stats_v1",
    "executor_count": 4,
    "shard_count": 4,
    "effective_admission_window_size": 36,
    "claim_window": 0,
    "chunk_buffer_limit_effective": 4,
    "totals": {
      "attempts": 0,
      "immediate_proceed": 0,
      "proceed_after_wait": 0,
      "terminal_stop": 0,
      "window_full_attempts": 0,
      "window_full_observations": 0,
      "cv_waits": 0,
      "cv_timeouts": 0,
      "cv_wakeups": 0,
      "cv_errors": 0,
      "mutex_wait_ns": 0,
      "mutex_hold_ns": 0,
      "cv_wait_ns": 0,
      "wake_to_admit_count": 0,
      "wake_to_admit_ns": 0,
      "window_size_min": 0,
      "window_size_max": 0
    },
    "per_executor": [
      {
        "index": 0,
        "node": 0,
        "started": 1,
        "attempts": 0,
        "...": "same counters as totals"
      }
    ]
  }
}
```

- `executor_count` and `shard_count` are per-run configuration fields;
  `shard_count` is `global_num_nodes`.
- `effective_admission_window_size` is computed from the single authoritative
  `fr_dist_admission_window()` helper at report time;
  `chunk_buffer_limit_effective` is its floored `L_eff`.
- `window_size_min` / `window_size_max` are the observed range across window
  predicate evaluations in that executor/run (0 if no predicate ran).
- `totals` is the post-join sum over `per_executor` (except window min/max,
  which are min/max over non-zero per-executor values).

### Metric definitions / attribution

All durations use `CLOCK_MONOTONIC` (`fr_dist_now_ns()`). Counters are stored
per executor in `struct fr_dist_node_stat` (owning thread only; no
contended global atomic RMW), aggregated in `fr_dist_report()` after join.

- `attempts`: calls to `fr_dist_wait_window`.
- `immediate_proceed`: attempts returning `proceed=1` without any
  condition-variable wait.
- `proceed_after_wait`: attempts returning `proceed=1` after >=1 wait.
- `terminal_stop`: attempts returning `proceed=0` (cancelled/failed/abort/
  limit/EOF terminal or condition-variable error); `attempts =
  immediate_proceed + proceed_after_wait + terminal_stop`.
- `window_full_attempts`: attempts that observed the full-window predicate
  at least once.
- `window_full_observations`: full-window predicate observations; each leads
  to one timed wait, so this equals `cv_waits`.
- `cv_waits`: number of `pthread_cond_timedwait(&c->cv_publish, ...)` calls.
- `cv_timeouts` / `cv_wakeups` / `cv_errors`: wait return
  `ETIMEDOUT` / `0` / other; partition `cv_waits`.
- `mutex_wait_ns`: time in the admission function's initial
  `pthread_mutex_lock(&c->mu)` (pre-lock to post-lock timestamps).
- `mutex_hold_ns`: total time holding `c->mu` inside `fr_dist_wait_window`
  (post-lock to pre-unlock elapsed minus time spent inside
  `pthread_cond_timedwait`, which releases the mutex). Includes terminal/
  window checks and the post-loop `proceed` computation.
- `cv_wait_ns`: total duration of `pthread_cond_timedwait` calls, measured
  from the existing monotonic timestamp read immediately before building the
  50 ms deadline through the call's return (includes internal mutex
  reacquisition while waking).
- `wake_to_admit_count` / `wake_to_admit_ns`: for attempts that waited and
  ultimately returned `proceed=1`, duration from return of the last
  timed wait (or timeout) to the pre-unlock timestamp after the post-loop
  `proceed` predicate. `wake_to_admit_count == proceed_after_wait`.

**Attribution:** only `fr_dist_wait_window`'s admission-mutex usage is
instrumented. The other `c->mu` critical sections in `fr_dist_executor`
(input-turn wait, descriptor commit, publication) are deliberately not
attributed here.

### Overhead

- Disabled: one cached `c->adm_stats` branch per attempt; no clock calls, no
  counter stores, no report schema change.
- Enabled (analytical; not benchmarked in this phase): 3 monotonic clock
  reads per admission attempt (pre-lock, post-lock, pre-unlock) plus 1 added
  monotonic clock read per full-window wait (the existing deadline clock read
  is reused as the wait-start timestamp), plus per-executor plain counter
  increments and 1 atomic-free JSON report field. No global atomic RMW was
  added. On Linux `clock_gettime(CLOCK_MONOTONIC)` normally goes through the
  vDSO (tens of nanoseconds); the coordinator's serial Phase B campaign must
  quantify the actual enabled-vs-disabled delta.

### Important Bash frontend caveat

Per the work-order scope, `frun.bash` and `ring_loadables/*` embedded binary
blobs were **not** modified. The Python substrate was rebuilt from current
sources (`make -f Makefile.substrate python-substrate`) and exercises this
instrumentation. Bash benchmark cells use the shipped embedded DPL blob
until the normal blob refresh/rebuild workflow is run; that blob predates
this branch and will not emit `admission_window_stats`.

## 3. Files changed

- `distributed_pwrite_lazy.c`
  - per-executor Phase A diagnostic fields and aggregation;
  - `fr_dist_admission_window()` single-source window computation;
  - `fr_dist_adm_stats_enabled()` runtime resolver;
  - observation-only instrumentation in `fr_dist_wait_window`;
  - optional `admission_window_stats` JSON section in `fr_dist_report`;
  - `adm_stats` initialization once at DPL entry.
- `python/tests/test_dpl_admission_window_stats.py`
  - byte-exact off/on correctness, report presence/absence, schema and
    aggregate consistency, slow-UDF full-window wait coverage, window-bound
    check, and unknown-size `claim_window` cap coverage.
- `dev/supervisor/WO-DPL-ADMISSION-WINDOW-FASTPATH/PHASE_A_INSTRUMENTATION_REPORT.md`
  (this report).

No protected files were modified (`forkrun_ring.c`, `forkrun_ring.h`,
`forkrun_substrate.h`, `substratestubs.c`, `stage0/dist_ingest/dist_ingest.c`,
`stage0/dist_ingest/dist_ingest.h`), and no DPL publication ordering,
per-node queues, scanner, worker scheduling, output ordering, read-ahead
semantics, or DPL/DZC transfer selection was changed.

## 4. Correctness tests run (exact commands and results)

All commands run from the worktree with unique
`TMPDIR=/tmp/opencode/tmp-WO-DPL-ADMISSION-WINDOW-FASTPATH`.

Build:

```
make -f Makefile.substrate python-substrate
```

Result: success (`python substrate artifact: python/forkrun/libforkrun_python.so`,
`python-substrate OK`).

New Phase A tests (run three consecutive times, all exact):

```
cd python/tests
python3 -m unittest -v test_dpl_admission_window_stats
```

Result: `Ran 2 tests in ~2.05-2.09s - OK` each run.
Covered: off/on byte-exact output, off report lacks
`admission_window_stats`, on report has schema + per-executor sums,
`attempts == immediate_proceed + proceed_after_wait + terminal_stop`,
`cv_waits == cv_wakeups + cv_timeouts + cv_errors`,
`window_full_observations == cv_waits`,
`wake_to_admit_count == proceed_after_wait`, slow-UDF full-window waits
(`cv_waits > 0`, `cv_wait_ns > 0`, `window_full_attempts > 0`), same
claim/acquired/materialized totals and bounded `max_read_ahead_claims`, and
unknown-size `FR_DIST_TEST_WINDOW=8` effective-window cap reporting.

Focused existing DPL correctness tests:

```
cd python/tests
python3 -m unittest -v test_dpl_admission_window_stats test_ingest_death_contract test_dpl_q_sentinel test_dpl_q_parity test_dpl_overcommit
```

Result: `Ran 36 tests in 3.636s - OK`.

Additional relevant DPL tests:

```
cd python/tests
python3 -m unittest -v test_dpl_zero_copy test_dpl_pipe_resize.TestDplPipeWindowSeam test_dpl_numa_blind test_dpl_frontend_parity.TestPythonDplFresh
```

Result: `Ran 18 tests in 60.245s - OK`.

```
cd python/tests
python3 -m unittest -v test_dpl_window
```

Result: `Ran 1 test in 4.019s - OK`.

Long soak/wedge/performance suites were intentionally not run in this Phase A
branch; the coordinator runs the serial benchmark campaign.

## 5. Phase status

**Phase B benchmark results: completed by coordinator — see
`PHASE_B_AND_FINAL_REPORT.md`.** Outcome A (instrumentation-only): the
measured admission-mutex cost is immaterial and Phase C/D fast path was not
implemented. No unlocked admission fast path, reservation protocol,
lock-scope change, or memory-ordering change was implemented in this branch.
