# WO-DPL-PER-EXECUTOR-ACCOUNTING — worklog / report

- **Baseline SHA:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
  (`fix(g8): make quota advisory explicit; require full DPL report schema`)
- **Branch:** `WO-DPL-PER-EXECUTOR-ACCOUNTING`
- **Worktree:** `/tmp/opencode/worktrees/WO-DPL-PER-EXECUTOR-ACCOUNTING`
- **Disposition:** implemented; audit established semantic equivalence;
  coordinator benchmark result neutral (no reproducible benefit).
- **Implementation commit:** `4b68c3d1`
- **Benchmark results:** coordinator serial campaign completed — see §7
  and `benchmarks/`.
- **Push:** coordinator pushes this branch after report finalization (see §7).

## 1. Scope of change

Removed the two per-claim global accounting RMWs in
`distributed_pwrite_lazy.c`:

```c
__atomic_fetch_add(&c->total_acquired, len, __ATOMIC_SEQ_CST);
__atomic_fetch_add(&c->total_materialized, len, __ATOMIC_SEQ_CST);
```

and replaced them with a single post-join aggregation of the existing
private per-executor counters (`c->stats[i].bytes_acquired` /
`bytes_materialized`) in `ring_numa_ingest_distributed_pwrite_lazy_main`.
No other publication, queue, scheduling, chunk-size, output-ordering,
or transfer-selection logic was changed. Protected substrate/ring/stage0
files and `frun.bash` / `ring_loadables/*` were not modified.

Only files changed/added:

- `distributed_pwrite_lazy.c` — remove the two per-claim global RMWs;
  add post-join aggregation; comments on the removed updates.
- `test_dpl_per_executor_accounting.c` (new) — deterministic standalone
  C correctness matrix driving the production DPL entry point.
- `python/tests/test_dpl_per_executor_accounting.py` (new) — compiles/runs
  the C matrix and checks end-to-end DPL report accounting via the
  production Python substrate.
- `dev/supervisor/WO-DPL-PER-EXECUTOR-ACCOUNTING/WORKLOG.md` (this file).

## 2. Mandatory source audit (baseline `04c912de`)

Searched all C/Python/Bash sources for `total_acquired` and
`total_materialized`; all production references are confined to
`distributed_pwrite_lazy.c` (plus test references in the legacy
`test_dpl_standalone_core.c`, which is not part of the current build).
No external producer/consumer maps the per-run `struct fr_dist_ctx`
(it is a stack-local context inside the ingest entry).

### 2.1 Definitions and initialisation

| Item | Baseline location | Meaning / initialisation |
|---|---|---|
| `struct fr_dist_ctx.total_acquired` / `.total_materialized` | `distributed_pwrite_lazy.c:108-109` | Plain `unsigned long` fields, zeroed by `memset(&c, 0, ...)`. |
| Attach baseline seed | `2486-2487` | `c.total_acquired = att_B; c.total_materialized = att_B;` and independently `c.published_bytes = att_B;` (`2487`). `att_B` is the byte frontier of the inherited prefix (0 fresh). |
| Claim-origin fields | `2489` | `claim_base = att_P`, `claim_origin = att_B`; claim offset is `claim_origin + (i - claim_base) * Q`. |

### 2.2 Writes (per-claim)

- **Acquired** (`2063-2064` baseline): after the descriptor commit under
  `c->mu` and unlock, both `st->claims_acquired++/st->bytes_acquired += len`
  and `__atomic_fetch_add(&c->total_acquired, len, SEQ_CST)` occur at the
  same point with the same local `len`. This `len` is the validated
  actual bytes read from the source (after `FR_DIST_READ_CANCELLED`/error
  rejection, `raw_end_ok`, and cutoff discard checks). Commit/descriptor
  accounting happens for bytes actually committed as claim `i`.
- **Materialized** (`2087-2088` baseline): after successful materialization
  (or zero-copy transfer already placed `copied` bytes in the memfd),
  both `st->bytes_materialized += len` and
  `__atomic_fetch_add(&c->total_materialized, len, SEQ_CST)` occur at the
  same point with the same `len`. If the pwrite materialization fails
  (`2080-2084`), the executor increments `write_failures`, calls
  `fr_dist_fail`, and breaks **before** line 2087 — both the per-executor
  materialized counter and the old global materialized counter are
  skipped, while both acquired counters were already incremented.
- **No other write sites** exist for the two globals or for the two
  per-executor byte counters. `bytes_acquired`/`bytes_materialized` are
  private to executor `i` (`st = &c.stats[i]`; each thread has a distinct
  `st`), are never atomically updated, and are only read by
  `fr_dist_report` after join (and by the new aggregation after join).

### 2.3 Reads / consumers

| Consumer | Baseline location | When | Value interpreted as |
|---|---|---|---|
| EOF sentinel `meta_eof->raw_offset = c->total_acquired` | `1081` in `fr_dist_publish_eof` | Post-join, under `c->mu` (call site `2705`) | logical byte offset of end-of-stream prefix (`raw_length=0` sentinel) |
| Report JSON `total_acquired` / `total_materialized` | `2164`/`2172` | Post-join (`2711`) or attach already-sentinel finisher (`2596`, no executors spawned) | report totals (report still emitted on failure/cancel before return) |
| Cutoff clamp `c.total_acquired = published_bytes; c.total_materialized = published_bytes;` | `2695-2698` | Post-join, only when `limit_reached` | published prefix byte count (`published_bytes` is the published/committed prefix truth on the cutoff path) |
| Consistency check `if (c.total_acquired != c.total_materialized || c.total_materialized != published_bytes) failed = 1;` | `2699` | Post-join | independent reconciliation of acquired vs materialized vs published |
| Claim/queue consistency check (`next_publish`, `published_count`, `total_claims`) | `2700` | Post-join | publication accounting; unchanged |
| Test reads | `test_dpl_standalone_core.c` (`164,257,285,492`) | test-side `fr_dist_ctx` fields | not production consumers; legacy standalone file untouched |

**Pre-join consumer check:** none. `fr_dist_publish_eof` is called only
from the post-join block at `2703-2705`. `fr_dist_report` is called at
`2596` only on the attach sentinel-finisher early return (no executor
threads were spawned or joined; totals hold the seeded `att_B`) and at
`2711` after join. Startup failure (`2631-2641`) returns without report.
No other file or process has a pointer to this `fr_dist_ctx`.

### 2.4 Exact semantics per path

1. **Normal completion:** `total_acquired` and `total_materialized` are
   cumulative bytes of committed data claims (plus `att_B` on attach).
   At successful completion all committed claims are materialized and
   published, so acquired == materialized == published bytes and the EOF
   sentinel `raw_offset` is the logical input prefix length.
2. **Empty file:** no claim commits; totals = `att_B` (0 fresh); EOF
   sentinel at `raw_offset=0` (fresh). No division/edge difference.
3. **EOF sentinel `raw_offset`:** reads `total_acquired` after join and
   after the cutoff clamp, so it is the logical committed/published
   prefix offset (equals acquired materialized bytes). It is not a
   separate counter.
4. **Attach/restart:** `att_B` is seeded once into acquired, materialized
   and published at `2486-2487`; this generation's executor stats are
   zeroed (calloc) and count only new claims with indices
   `claim_base..`, offsets starting at `claim_origin`. Therefore adding
   the stats sum once to the seeded totals reproduces exactly the old
   `att_B + sum(new claim lens)` semantics; `att_B` is neither omitted nor
   double-counted. The attach-sentinel finisher returns before any
   executor and reports `att_B` unchanged.
5. **Cutoff/limit:** cutoff may leave committed-but-unpublished claims
   (or discarded in-flight claims). Per-claim `stats` and old globals
   both include only committed claims; both may include claims beyond
   the published prefix that committed before the publisher walker
   stopped. After join, `total_claims` is clamped to `next_publish`
   (`2666-2674`), then on `limit_reached` the totals are overwritten from
   `published_bytes` (`2695-2698`) exactly as before. The post-join
   aggregation happens before this clamp, preserving the exact old
   transient values and final clamp behavior. Sentinel offset and
   equality checks describe the published prefix.
6. **Cancellation/failure:** cancellation/abort before commit does not
   increment either stats or old globals; read error/transfer error
   before commit does not either. A materialization (pwrite) failure after
   descriptor commit increments acquired in both stats and old global,
   and increments materialized in neither; `fr_dist_fail` sets failure,
   no EOF sentinel is published, but `fr_dist_report` still emits the
   aggregated totals (so the mismatch remains observable). External
   cancellation without committed claims reports zero totals and no
   sentinel. All failure/report behavior preserved.
7. **Report generation:** reads the same fields at the same points; on
   attach sentinel finisher totals remain seeded `att_B`; on ordinary runs
   they are now `att_B + sum(stats)`; on cutoff they are clamped as above.

### 2.5 Per-executor equivalence proof

For every executor `i`, the two private stat increments and the two
removed global fetch-adds were paired at the same program points with the
same `len` and same guards:

- acquired: `st->bytes_acquired += len` immediately followed by the
  removed `total_acquired` fetch_add; both after the commit unlock and
  before pwrite. No branch between them.
- materialized: `st->bytes_materialized += len` immediately followed by
  the removed `total_materialized` fetch_add; both after successful
  pwrite (or zero-copy already copied) before `claim_done`. On pwrite
  failure neither runs.

The stats structs are distinct per-worker slots (`workers[i].st =
&c.stats[i]`), written only by the owning executor thread, and
`pthread_join` on every executor is a synchronization point making all
writes visible before the aggregation (and before report/EOF/validation).
No code reads the totals before that join. Unsigned addition is
associative modulo `unsigned long`, matching the old atomic adds'
modular wrap semantics. Thus for all `num_nodes` executors:

`total_acquired == baseline_att_B + sum_i stats[i].bytes_acquired`
and
`total_materialized == baseline_att_B + sum_i stats[i].bytes_materialized`

at every post-join read, with identical failure/cancel/cutoff semantics.

### 2.6 Independent validation preserved

`published_bytes` remains independently maintained: seeded with `att_B`
on attach, incremented only at publication (`1020` baseline), or for
fresh sized non-limit runs recomputed from `c.claim_len[]` (`2680-2686`).
The check at `2699` compares the **aggregated executor stats** against
this independently derived published value; it is not derived from the
same value on non-cutoff runs. On the cutoff branch the existing
reconciliation assigns both from `published_bytes`; that pre-existing
behavior is preserved verbatim. `total_claims` / `next_publish` /
`published_count` checks and failure flag logic are untouched.

### 2.7 Memory ordering

Removed only the two per-claim `__ATOMIC_SEQ_CST` RMWs proven redundant.
No remaining atomic was weakened or reordered; post-join reads rely on
`pthread_join` (ordinary POSIX/C synchronization for the private stat
writes). No new synchronization primitive or lock was added.

## 3. Implementation

`distributed_pwrite_lazy.c`:
- removed the two `__atomic_fetch_add` calls at the former commit and
  materialization points, leaving the existing per-executor increments
  and explanatory comments;
- after the `pthread_join` loop, sum `c.stats[i].bytes_acquired` and
  `c.stats[i].bytes_materialized` over `i < num_nodes` and add each sum
  once to the corresponding field (already seeded with `att_B` or 0);
- all existing cutoff clamp, EOF publication, validation, report, and
  failure paths are unchanged.

## 4. Tests added

### 4.1 Deterministic standalone C matrix

`test_dpl_per_executor_accounting.c` includes the production
`distributed_pwrite_lazy.c` with only the existing
`FR_DIST_TEST_STUB_SETUP` placement seam and drives the real
`ring_numa_ingest_distributed_pwrite_lazy_main` entry point. It covers:

- empty regular file;
- single chunk;
- partial final chunk;
- multi-chunk / multi-executor;
- non-contiguous logical shards (global space 8, selected `0,2,5,7`);
- high executor/shard concurrency (16 executors, 256 claims);
- zero-copy pread-only transfer path (`pread-v1`);
- unknown-size pipe input (window mode);
- normal EOF sentinel exact `raw_offset` and empty-file sentinel;
- cutoff/limit: deterministic single-executor prefix and multi-executor
  clamp consistency;
- executor failure after acquisition before materialization (pwrite to
  read-only fd: acquired=4, materialized=0, write_failures=1, no EOF);
- external cancellation while blocked on an empty pipe (no claims/EOF);
- attach/restart with nonzero inherited offset (`P=2`, `B=8`, total 20,
  Q=4; verifies generated bytes start at 8, prefix bytes preserved,
  report totals=20 while node stats sum=12);
- attach finisher on an already-published sentinel (baseline `B=6`
  reported once, no executor stats);
- report reconciliation against independently derived per-node stats,
  metadata published sum, and sentinel offset (exact expected byte counts
  catch both over- and under-counting).

### 4.2 Python integration/report matrix

`python/tests/test_dpl_per_executor_accounting.py` compiles/runs the C
matrix and runs end-to-end `forkrun.map(..., dpl=True)` cases against
freshly built `python/forkrun/libforkrun_python.so`:
empty, single chunk, partial final, multi-chunk/multi-executor, multiple
logical shards (`@8`), and high executor/shard concurrency (`@8` with 66
claims). It checks byte-exact output and report invariants:
`total_acquired == total_materialized == len(data)`,
`sum(node.bytes_acquired) == sum(node.bytes_materialized) == len(data)`,
`sum(node.claims_acquired) == total_claims`, `attach_mode==0`,
`claim_base==claim_origin==0`, zero failures/cancellations.

## 5. Commands and results

Build:

```
mkdir -p /tmp/opencode/tmp-WO-DPL-PER-EXECUTOR-ACCOUNTING
export TMPDIR=/tmp/opencode/tmp-WO-DPL-PER-EXECUTOR-ACCOUNTING
cd /tmp/opencode/worktrees/WO-DPL-PER-EXECUTOR-ACCOUNTING
make -f Makefile.substrate python-substrate
```

Result: `python-substrate OK` (`libforkrun_python.so` rebuilt; only
pre-existing warnings in untouched code).

Standalone C matrix (compile and 5 consecutive runs):

```
gcc -O1 -g -Wall -Wextra -pthread -DFR_DIST_TEST_STUB_SETUP -I. \
    test_dpl_per_executor_accounting.c -o "$TMPDIR/test_dpl_per_executor_accounting"
for i in 1 2 3 4 5; do timeout 120 "$TMPDIR/test_dpl_per_executor_accounting"; done
```

Result: all 5 runs printed
`ALL DPL PER-EXECUTOR ACCOUNTING CHECKS PASSED`, exit 0 (only
pre-existing compiler warnings from `distributed_pwrite_lazy.c`).

New + focused existing DPL tests:

```
cd python
python3 -m unittest -v \
  tests.test_dpl_per_executor_accounting \
  tests.test_dpl_frontend_parity \
  tests.test_dpl_q_sentinel \
  tests.test_dpl_q_parity \
  tests.test_dpl_zero_copy \
  tests.test_dpl_zc_fault_injection \
  tests.test_dpl_overcommit \
  tests.test_dpl_limit_bash \
  tests.test_ingest_death_contract \
  tests.test_dpl_g6_combined_pressure
```

Result: `Ran 65 tests in 4.725s — OK (skipped=5)` (the 5 skips are the
G6 combined-pressure tests requiring the separately built g6 test
substrate `FORKRUN_G6_TEST_LIB`; the G6 production-separation check
passed). This includes frontend recovery/restart attach tests
(`TestPythonDplRecovery`), fresh/empty/single/partial/multi matrix,
Bash cutoff/limit tests, zero-copy fault injection, overcommit/shard
tests, and q-clamp/sentinel tests.

Additional DPL tests (pipe window, NUMA blind, read-ahead window):

```
cd python
python3 -m unittest -v \
  tests.test_dpl_pipe_resize \
  tests.test_dpl_numa_blind \
  tests.test_dpl_window
```

Result: `Ran 10 tests in 65.129s — OK`.

Not run (per dispatch instruction to keep testing fast/functional and
avoid long soak/perf suites): `test_dpl_scanner_wedge.py` (10 GiB × 30
soak), full benchmark matrices. No performance timing was measured by
this agent.

### Mutation checks (test sensitivity)

On temporary copies of `distributed_pwrite_lazy.c`:

- remove the post-join aggregation (undercount): C matrix fails with 58
  checks (e.g. `single-chunk total_acquired=0 expected=8`,
  `pwrite-failure total_acquired=0 expected=4`, attach `8 expected=20`);
- double the aggregation (overcount): fails with 57 checks (totals
  doubled, e.g. `single-chunk total_acquired=16 expected=8`);
- add `claim_origin` again on top of the seeded baseline (attach
  double-count): fails with 7 checks (`attach-continue total_acquired=28
  expected=20`, etc.).

## 6. Caveats

- `frun.bash` embeds the shipped loadable blobs and was intentionally
  not modified; Bash-frontend tests (`test_dpl_limit_bash`,
  `test_dpl_overcommit` Bash arms, `test_dpl_numa_blind` Bash arm) thus
  exercise the shipped blob, as documented by those tests, while the
  Python substrate and the standalone C matrix exercise the changed
  `distributed_pwrite_lazy.c` directly.
- The legacy root `test_dpl_standalone_core.c` is stale (references
  removed helper `fr_dist_read_full`); it was not resurrected or
  modified. The new standalone test provides the deterministic coverage.
- Multi-executor cutoff has an inherent pre-existing race (some
  allocated claims past/sub-cutoff can be discarded when another
  executor sets `limit_reached`); the new test asserts the single-
  executor exact cutoff prefix and, for multi-executor, verifies the
  join clamp via independently derived published metadata/EOF index
  rather than assuming a fixed claim count.
- Benchmark protocol (§7 of WO1) was run by the coordinator after this
  implementation; see §7 below. The initial implementation agent ran no
  timing comparisons.

## 7. Coordinator serial benchmark results

- **Baseline SHA:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
- **Candidate implementation commit:** `4b68c3d1`
- **Raw data / harness / exact commands:** `benchmarks/` (`raw.jsonl`,
  `wo1-summary.json`, `wo1-summary.md`, `commands.md`, `harness/`,
  `logs/`, `excluded/`).
- **Method:** paired interleaved A/B, 1 discarded warmup + 5 measured reps
  per arm per case, arm order alternates each rep; fresh driver process
  per run; `forkrun.map(..., dpl=True, order="index")` timed from call
  through output consumption (`perf_counter_ns`). Same fixture, Q,
  workers, nodes, and machine for both arms. Host i9-7940X 28t single
  socket fake NUMA 4 nodes (`numa=fake=4`); Python 3.14.10. Fixtures
  read-only in `/dev/shm/g8-bench-inputs`: `W1-large.bin` (10 GiB),
  `ML-LIGHT-p2g.bin` (2 GiB). All included runs verified (discard report
  totals == file size; JSON full-output byte count + xxh3_128 digest).

| case | baseline median ms | candidate median ms | delta | baseline range | candidate range |
|---|---:|---:|---:|---:|---:|
| discard-high-n8-q64K | 3558.78 | 3580.09 | +0.60% | 3556.99–3676.31 | 3574.62–3654.84 |
| discard-high-n8-q2M | 1663.34 | 1655.04 | −0.50% | 1641.95–1705.71 | 1648.94–1708.90 |
| discard-low-n2-q2M | 1886.64 | 1872.34 | −0.76% | 1865.75–1909.36 | 1847.32–1908.73 |
| json-scan-n4-q2M | 6322.86 | 6312.51 | −0.16% | 6285.93–6350.09 | 6266.32–6343.13 |

- **Conclusion:** the two per-claim global RMWs were not a measurable
  bottleneck on this host. Deltas are mixed-sign and within run-to-run
  spread; no reproducible improvement. The implementation is semantically
  equivalent and correct, but the performance hypothesis is **not
  supported**. Per WO1, do **not** merge automatically; keep the branch
  isolated with this neutral result.
- **Notable exclusions:** `benchmarks/excluded/` retains the initial
  pilot (harness digest bug) and superseded JSON runs (fixture's truncated
  final line triggered payload retry/poison before the tolerant payload
  was used); details in `benchmarks/commands.md`.
- **Push:** this branch (including benchmark report commit) is pushed to
  `origin/WO-DPL-PER-EXECUTOR-ACCOUNTING` by the coordinator; no merge.
