# WO2 — DPL known-size claim allocator: SC FAA experiment

## Identity

- **Baseline commit (verified starting HEAD):**
  `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
  ("fix(g8): make quota advisory explicit; require full DPL report schema")
- **Baseline branch (remote integration branch containing the commit):**
  `origin/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`
- **Worktree branch:** `WO-DPL-KNOWN-SIZE-FAA`
- **Worktree path:** `/tmp/opencode/worktrees/WO-DPL-KNOWN-SIZE-FAA`
- **Baseline status:** clean working tree at start; branch created from the
  verified baseline commit listed above.
- **Protected files:** `forkrun_ring.c`, `forkrun_ring.h`,
  `forkrun_substrate.h`, `substratestubs.c`, `stage0/dist_ingest/dist_ingest.*`,
  `frun.bash`, and `ring_loadables/*` were **not modified**.
- **Implementation commit:** `edbc1428`
- **Benchmark results:** coordinator serial campaign completed — see
  "Coordinator benchmark results" below and `benchmarks/` (neutral; no
  reproducible benefit).
- **Push:** coordinator pushes this branch after report finalization.

## Source audit (fresh against baseline source)

All line references are to `distributed_pwrite_lazy.c` as of the implementation
diff; the audit was performed before editing.

### 1. Allocator (`fr_dist_alloc_claim`)

Baseline was a bounded CAS loop on `c->next_claim` using
`__ATOMIC_SEQ_CST` for the initial load and CAS success/failure.

- Unknown-size/window mode (`c->claim_window != 0`):
  - Loads `next_publish_mirror` with `__ATOMIC_SEQ_CST`;
    rejects `old == ULONG_MAX`;
    rejects when `mp <= old && old - mp >= claim_window`;
  - CAS success returns `old`, failure retries with `expected`;
  - no absolute capacity bound (absolute claim indices grow indefinitely;
    array slot is `i % claim_window`).
- Non-window fallback (`claim_window == 0`, non-known-size synthetic cases):
  - rejects `old >= capacity || old == ULONG_MAX`;
  - otherwise same CAS.
- `FR_DIST_CLAIM_NONE` is `~0ul`; callers treat it as an internal failure
  (`fr_dist_fail`), not as EOF.

### 2. Known-size capacity calculation and allocation

`main` sets `total = (unsigned long)st.st_size - src_base` only when
`fstat()` reports `S_ISREG(st.st_mode) && st.st_size >= 0`; `src_base` is
always `0` (fresh DPL resets the regular-file fd to offset 0; attach requires
`dpl_launch_src_base == 0`). Otherwise `total = ~0ul` (unknown-size sentinel).

`fr_dist_capacity_compute(total, Q, num_executors)`:

- Unknown sentinel (`total == ~0ul`): returns `FR_DIST_CLAIM_WINDOW` (4096
  default, test seam `FR_DIST_TEST_WINDOW` 8..4096). No slack.
- Known size:
  - `claims = ceil(total / Q)`, with the overflow check ordered *before*
    the addition (this WO).
  - `num_executors < 0` rejected; `slack = 4 + num_executors` with overflow
    check; `capacity = claims + slack` with overflow check; minimum capacity
    16; both `SIZE_MAX / sizeof(int)` and `SIZE_MAX / sizeof(unsigned long)`
    representability checks reject values calloc cannot represent.
- Arrays `claim_done`, `claim_off`, `claim_len`, `claim_node` are all
  `calloc(capacity, ...)`, so every sized-mode indexable slot is `0..capacity-1`.

### 3. Claim-index initialization and update sites

- Fresh init: `next_claim = input_turn = next_publish = total_claims =
  published_count = 0`; `claim_base = claim_origin = 0`.
- Attach init: `next_claim = input_turn = next_publish = total_claims =
  published_count = att_P`; `claim_base = att_P`, `claim_origin = att_B`;
  `total_acquired = total_materialized = published_bytes = att_B`.
- Only modification of `next_claim` after threads start is
  `fr_dist_alloc_claim`'s atomic RMW (CAS or, on the new known-size path,
  FAA). No non-atomic stores exist outside init.
- `next_claim` names the next unissued ticket; `next_publish` is the ordered
  publication frontier; `input_turn` is the ordered-reader turn.

### 4. Claim index → byte offset mapping

Executor (`fr_dist_executor`):

```
raw_off = claim_origin + (i - claim_base) * Q
```

checked by `fr_dist_claim_off_ok()` (multiplication overflow, `off_t`
representability, `raw_off + Q`) and by
`raw_off > ULONG_MAX - claim_origin`. Fresh: `base=origin=0` → `i*Q`.
Attach: `fr_dpl_attach_derive()` proves the prior frontier metadata matches
`(P-1)*Q + len`, so continued claim offsets are `B + (i-P)*Q`, equal to `i*Q`
for the only case where more data can follow (full prior chunks); if the last
prior claim was partial, `B == total` and the first new ticket is terminal.
This mapping is unchanged by the WO.

### 5. Claim metadata indexing and lifetime

`fr_dist_slot(c, i)` is `i` when `claim_window == 0` (known-size/attach),
else `i % claim_window`.

Known-size metadata writes (`claim_off/len/node`) happen under `c->mu` after
read/transfer and before `claim_done[i] = 1`. Publication reads them under
`c->mu` in claim order. Arrays are freed only after all executors are joined
and final publication/EOF/report completes. Window-mode slots are recycled
only after `next_publish_mirror` advances past the previous occupant and the
publisher clears `claim_done`; known-size mode never recycles slots.

### 6. Terminal out-of-range ticket path

After `fr_dist_alloc_claim` returns `i` (not `NONE`), the executor computes
`raw_off`; for `total_known != ~0ul`:

```
if (raw_off >= c->total_known) break;   /* known EOF: not a failure; no read */
```

No metadata is written or read for such a ticket; the executor exits the
loop. This behavior is retained exactly. It breaks before any input read,
descriptor commit, or metadata indexing.

### 7. Attach/restart initialization and inherited offset

- `attach_mode` requires a sized regular file (`total != ~0ul`), identity
  match, `dpl_launch_src_base == 0`, and `att_P < capacity`.
- `fr_dpl_attach_derive()` validates the published frontier and derives
  `att_B`; source fd is then repositioned to `att_B` (inherited cursor
  position otherwise irrelevant). Continuous absolute claim indices start at
  `claim_base = att_P`, so new offsets begin at `att_B`.
- Capacity is computed from the full file total and selected executor count,
  identical to fresh; attach does not shrink it. Since published frontier
  `att_P <= ceil(total/Q)` (partial-final case has `B == total`), all new data
  tickets are `att_P .. ceil(total/Q)-1`, and each executor can add at most
  one terminal ticket at `>= ceil(total/Q)`.

### 8. Unknown-size claim-window recycling

Untouched. Unknown-size mode has `claim_window = capacity` (window slots),
`next_publish_mirror` gate, modulo slot indexing, and publisher clearing
`claim_done[slot] = 0` before releasing the slot via the mirror store. The
new FAA branch is not taken because `claim_window != 0` (and
`src_is_regular == 0` / `total_known == ~0ul`).

### 9. Readers of `next_claim` and ordering

- `fr_dist_alloc_claim`: CAS path load/CAS `__ATOMIC_SEQ_CST`; new FAA fetch-add
  `__ATOMIC_SEQ_CST`.
- `fr_dist_limit_reached`: relaxed load; compares issued claims vs
  `limit_cutoff_major` for `-n` cutoff.
- `fr_dist_wait_window`: `__ATOMIC_SEQ_CST` load of `next_claim` under
  `c->mu`; compares `next_claim - next_publish` against read-ahead bound `W`.
- Executor max-read-ahead diagnostic: relaxed load after allocation.
- No other writer/reader exists.

### 10. Existing atomic orders

- Claim allocator CAS: `__ATOMIC_SEQ_CST` (load + CAS success/failure).
- Window mirror release: publisher `__atomic_store_n(..., __ATOMIC_SEQ_CST)`
  after clearing done; allocator loads mirror `__ATOMIC_SEQ_CST`.
- Other publication/queue stores use release/acquire/relaxed as documented in
  source; none were changed.

## Capacity / ticket proof

Let:

- `T = total` (known file size, `0 <= T <= INT64_MAX` on LP64 targets;
  `st_size` is nonnegative `off_t`, and the regular-file branch is the only
  source of `total != ~0ul`),
- `Q >= 1`, `Q <= SIZE_MAX`, `Q <= INT64_MAX`,
- `C = ceil(T / Q)` (for `T=0`, `C=0`),
- `E = num_executors = selected logical node count`, `1 <= E <= 512`
  (`FR_MAX_LOGICAL_NODES`), because `global_num_nodes <= FR_DIST_MAX_NODES`
  and selected count `<= global_num_nodes` and nonempty.

1. **Maximum valid data claims.** A fresh executor's claim `i` has data if
   `i*Q < T`, i.e. `i <= C-1` when `T>0`; there are exactly `C` data claims.
   With attach at valid frontier `P`, prior claims `0..P-1` covered `[0,B)`
   (`B = att_B`, `P <= C`); this generation's new data claims are
   `P..C-1`, at most `C-P <= C`. Claim metadata indices for all data claims
   are in `0..C-1`.
2. **Maximum terminal tickets.** In known-size mode, the first ticket with
   `raw_off >= T` executes `break` immediately; an executor never allocates
   a second ticket after that. Therefore each of the `E` executors can
   allocate at most one terminal ticket, and total terminal tickets are at
   most `E`. Absolute terminal ticket indices are at most `C + E - 1`
   (fresh: `C..C+E-1`; attach: first terminal is still `C` when it exists,
   since `P <= C` and `B == P*Q` while remaining full chunks exist).
3. **No executor issues >1 terminal ticket.** Proven by the unconditional
   `break` in the `raw_off >= total_known` branch before the loop repeats;
   no retry/continue path exists after that branch for a terminal ticket.
4. **Attach/restart does not increase ticket/capacity needs.** Init starts at
   `att_P < capacity`; the same `C+E-1` absolute bound applies; capacity is
   computed from full `T` and `E`, not reduced by `att_P`. (`att_P` is the
   published data frontier; if the predecessor already published the EOF
   sentinel, the finisher-only attach path returns before executors spawn.)
5. **Arithmetic cannot overflow before the capacity check.**
   - `total` is at most `INT64_MAX`, never the `~0ul` sentinel (LP64; all
     supported build targets are LP64).
   - `full = T / Q <= T <= INT64_MAX`; `extra` is 0 or 1; the check
     `full > ULONG_MAX - extra` precedes `claims = full + extra`; on LP64 it
     cannot trigger for reachable `T`, but it is ordered to fail closed for
     arbitrary helper inputs.
   - `slack = 4 + (unsigned)E`; `E` is nonnegative and `<=512`; checks for
     negative/overflow precede additions; `claims + slack` checked before
     add; minimum 16 cannot overflow.
   - Both allocation element-size products are checked against `SIZE_MAX`
     before `calloc`; failure returns `EXECUTION_FAILURE`.
   - `fr_dist_claim_off_ok` and `fr_dist_raw_end_ok` are checked before the
     executor maps/uses byte ranges; overflow/`off_t` overflow fails closed.
6. **Every metadata-indexing ticket is within capacity.** Every ticket
   returned by `fr_dist_alloc_claim` on the known-size path satisfies
   `ticket < capacity` (post-FAA guard); all metadata writes/reads use
   `fr_dist_slot = ticket` in sized mode, hence `< capacity`. For valid
   execution, tickets are at most `C+E-1` and `capacity = max(16,
   C+4+E) >= C+4+E > C+E-1`; terminal tickets satisfy the same bound and
   break before metadata access.
7. **Metadata cannot be reused/overwritten prematurely.** Sized mode sets
   `claim_window=0`; `fr_dist_slot` is identity; arrays are never recycled;
   slots `<P` on attach are never accessed by the new generation (publisher
   starts at `next_publish=P`; executors start `next_claim=P`); unused
   slots `>=C` (including terminal ticket slots) receive no writes; lifetime
   spans through join + final publish + EOF + report. C harness checks prior
   slots and all slots `>=C` remain sentinel-filled.
8. **Guard ordering / fail-closed.** FAA computes `ticket = fetch_add(...)`
   then immediately checks `ticket >= capacity` before returning; `NONE` is
   mapped by the executor to `fr_dist_fail(c)` before the known-size
   `raw_off` check, so an impossible ticket is an internal failure
   (`failed=1`, no publication/EOF), never ordinary EOF. This ordering is
   tested in the C harness by forcing `next_claim = capacity` and asserting
   `failed==1`, `total_claims==0`, zero metadata writes.

### Memory ordering decision

The new FAA path uses `__ATOMIC_SEQ_CST`:
`__atomic_fetch_add(&c->next_claim, 1ul, __ATOMIC_SEQ_CST)`.

- It matches the prior CAS path's sequential-consistency ordering for claim
  allocation and remains compatible with the existing `__ATOMIC_SEQ_CST` load
  in `fr_dist_wait_window` and with `fr_dist_limit_reached`'s relaxed load of
  issued claims (atomicity/monotonicity preserved; no weaker order chosen).
- It does not replace or weaken any surrounding synchronization: ordered
  input reads still use `input_turn`/`c->mu`/condvars, metadata/commit and
  publication still use `c->mu` + release stores, and the unknown-size window
  mirror release/acquire pair is untouched. No relaxed/acq_rel weakening was
  introduced; a weaker-order analysis is explicitly out of scope for this WO.

## Implementation summary

Only `distributed_pwrite_lazy.c` changed in production code:

1. Overflow check in `fr_dist_capacity_compute` moved before the
   `ceil(total/Q)` addition (behavior-equivalent on reachable LP64 values,
   fail-closed ordering explicit).
2. Added `fr_dist_known_size_regular(c)`:
   `src_is_regular && total_known != ~0ul && !claim_window`.
   Authoritative single selection predicate, includes attach/restart.
3. In `fr_dist_alloc_claim`: when that predicate holds, obtain a unique
   ticket with SC FAA and reject `ticket >= capacity` with
   `FR_DIST_CLAIM_NONE` (caller existing `fr_dist_fail` path) before any
   metadata access; otherwise execute the original CAS loop unchanged
   (unknown-size bounded window/CAS path byte-for-byte preserved).
4. Existing known-size terminal check (`raw_off >= total_known` → `break`),
   claim-index→offset mapping, attach init, metadata layout, queue design,
   publication order, executor scheduling, chunk sizing, and DPL/DZC
   transfer selection are unchanged.

### SSoT self-review

- **Decision:** selecting the finite-ticket FAA vs bounded CAS/window
  allocator. Single implementation: `fr_dist_known_size_regular` consumed
  only by `fr_dist_alloc_claim`.
- **No parallel implementation**; unknown-size CAS loop is retained verbatim.
- **Ordering decision:** capacity guard is after ticket acquisition (needed
  to inspect ticket) and before any metadata indexing/return to caller.
- **Tests:** C harness exercises the predicate and both allocator paths;
  end-to-end tests exercise fresh, zero-copy, pread-only, oversharded and
  attach known-size runs; existing unknown-size window tests unchanged.
- No unrelated refactors or protected-file changes.

## Files changed

- `distributed_pwrite_lazy.c` — narrow known-size SC FAA path + overflow-order
  cleanup.
- `python/tests/test_dpl_known_size_faa.py` — new deterministic known-size
  matrix, oversharding, concurrency/repeat, transfer variants, fresh/attach
  offset, pipe smoke, and C harness invocation tests.
- `test_dpl_known_size_faa_core.c` — new standalone C proof harness
  (capacity/overflow, mode selection, FAA/CAS window, terminal/metadata
  bounds, attach nonzero offset, impossible-ticket fail-closed).
- `dev/supervisor/WO-DPL-KNOWN-SIZE-FAA/WORKLOG.md` — this report.

## Tests actually run (with unique TMPDIR, correctness only)

Environment for all commands:
`TMPDIR=/tmp/opencode/tmp-WO-DPL-KNOWN-SIZE-FAA`,
`PYTHONPATH=<worktree>/python`, run from `<worktree>/python/tests`.
Substrate built with `make -f Makefile.substrate python-substrate`.

1. New suite (run 3×, plus as part of combined run):
   ```
   python3 -m unittest -v test_dpl_known_size_faa
   ```
   Result: **10/10 tests OK** each run (3.2–3.6 s each).
   Includes:
   - 7-case `test_known_size_boundary_matrix` (empty, Q-1, exact Q,
     3×Q, 3×Q+1234, fewer chunks than executors @8, executors >> chunks @16);
   - `@2/@4/@8/@16` logical shard counts + noncontiguous
     `dpl_nodes="1,3,5,7"` over global 8;
   - 16-executor high concurrency 65-claim data repeated 3×;
   - 8-executor repeated runs 5×;
   - zero-copy and pread-only known-size variants;
   - fresh nonzero inherited fd offset reset;
   - deterministic attach/restart after observed nonzero frontier
     (`attach_mode=1`, `claim_base>=2`, `claim_origin=claim_base*Q`, exact
     output, exactly 2 pidfile generations);
   - unknown-size pipe smoke;
   - C harness compile/run.

2. Existing DPL correctness tests:
   ```
   python3 -m unittest -v test_dpl_known_size_faa \
       test_dpl_frontend_parity test_dpl_overcommit
   ```
   Result: **32/32 tests OK** (5.5 s).

   ```
   python3 -m unittest -v test_dpl_pipe_resize test_dpl_window \
       test_dpl_zero_copy test_dpl_zc_fault_injection
   ```
   Result: **13/13 tests OK** (7.1 s). Includes unchanged unknown-size
   8192-claim window, FR_DIST_TEST_WINDOW=8 wraparound plain/ZC and stalled
   executor, read-ahead stall bound, and ZC second-leg fault injections.

   ```
   python3 -m unittest -v test_dpl_q_sentinel test_dpl_q_parity \
       test_dpl_numa_blind test_dpl_limit_bash
   ```
   Result: **18/18 tests OK** (52.0 s).

3. Fast fault/concurrency/contract tests:
   ```
   python3 -m unittest -v test_fault test_concurrent test_spawn \
       test_ingest_death_contract
   ```
   Result: **34/34 tests OK** (1.85 s).

4. Standalone C harness, normal + sanitized:
   ```
   gcc -O1 -g -Wall -Wextra -pthread -DFR_DIST_TEST_STUB_SETUP \
       test_dpl_known_size_faa_core.c -o $TMPDIR/test_dpl_known_size_faa_core
   $TMPDIR/test_dpl_known_size_faa_core
   ```
   Result: `ALL DPL KNOWN-SIZE FAA CORE CHECKS PASSED`.
   Sanitized:
   ```
   gcc -O1 -g -Wall -Wextra -pthread -DFR_DIST_TEST_STUB_SETUP \
       -fsanitize=address,undefined -fno-omit-frame-pointer \
       test_dpl_known_size_faa_core.c -o $TMPDIR/test_dpl_known_size_faa_core_asan
   ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 \
       $TMPDIR/test_dpl_known_size_faa_core_asan
   ```
   Result: `ALL DPL KNOWN-SIZE FAA CORE CHECKS PASSED` (no ASan/UBSan reports).

## Caveats / residual notes

- **Benchmark protocol not run by this agent** per coordinator instructions:
  baseline/candidate DPL workloads, high/low executor counts, shard counts,
  raw runs/medians/spread remain **pending coordinator serial run**. No
  performance claim is made here.
- **Bash embedded engine blobs (`frun.bash`, `ring_loadables/*`) were not
  modified** (protected/out of scope). Bash end-to-end tests above still
  exercise the previously embedded CAS blob, not the candidate FAA code;
  Python/frontends and C harness exercise the candidate build.
- Existing build-only warnings in `distributed_pwrite_lazy.c`
  (`i_wake` set-but-unused, `started` set-but-unused) are pre-existing and
  untouched.
- The `-O1` C harness compiles the current TU with test-only
  `FR_DIST_TEST_STUB_SETUP`; it is a proof/behavior harness, not a NUMA
  placement or performance test.
- No changes to unknown-size stream allocator/window reuse, publication
  ordering, queue design, scheduling, output ordering, chunk sizing, or
  DPL/DZC transfer selection.

## Coordinator benchmark results

- **Baseline SHA:** `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
- **Candidate implementation commit:** `edbc1428`
- **Raw data / harness / exact commands:** `benchmarks/` (`raw.jsonl`,
  `wo2-summary.json/md`, `recheck-low-n2-q64K-raw.jsonl`,
  `recheck-summary.*`, `commands.md`, `harness/`, `logs/`, `excluded/`).
- **Method:** paired interleaved baseline vs candidate, 1 discarded
  warmup + 5 measured reps per arm per case (9 reps for the follow-up
  low-concurrency recheck), arm order alternates each rep; fresh driver
  process per run; `forkrun.map(..., dpl=True, order="index")` timed
  through output consumption (`perf_counter_ns`); identical fixtures/settings
  both arms. Host i9-7940X 28t single socket fake NUMA 4 nodes
  (`numa=fake=4`), Python 3.14.10. Fixtures: `W1-large.bin` (10 GiB),
  `ML-LIGHT-p2g.bin` (2 GiB). All included runs verified.

| case | baseline median ms | candidate median ms | delta | baseline range | candidate range |
|---|---:|---:|---:|---:|---:|
| discard-low-n2-q64K | 4887.45 | 4748.00 | −2.85% | 4741.64–4991.09 | 4725.79–4870.11 |
| discard-med-n4-q64K | 3544.92 | 3540.65 | −0.12% | 3524.48–3553.52 | 3531.17–3557.05 |
| discard-high-n8-q64K | 3506.76 | 3512.45 | +0.16% | 3494.03–3533.12 | 3501.33–3517.36 |
| discard-high-n8-q2M | 1657.06 | 1652.61 | −0.27% | 1610.92–1684.18 | 1636.67–1668.30 |
| json-scan-n4-q2M | 6349.80 | 6383.76 | +0.54% | 6251.11–6410.54 | 6264.60–6498.05 |

- **Anomaly and recheck:** the low-concurrency `discard-low-n2-q64K`
  showed −2.85% in the primary 5-rep suite. A pre-declared follow-up
  9-rep paired recheck gave baseline median 4939.00 ms vs candidate
  4884.81 ms (−1.10%), with overlapping ranges and higher candidate
  spread (candidate 4600.31–5280.89 ms, spread 13.9%; baseline
  4766.97–5004.49 ms, spread 4.8%). It did not reproduce as a clear win.
- **Conclusion:** FAA vs CAS in known-size mode is neutral; no
  reproducible end-to-end benefit beyond noise. The allocator proof and
  fail-closed guard are sound, but the performance hypothesis is **not
  supported**. Per WO2, do **not** merge automatically; keep isolated.
- **Exclusions:** superseded JSON runs (truncated final fixture line
  caused payload retry/poison before tolerant-payload rerun) retained in
  `benchmarks/excluded/` and documented in `benchmarks/commands.md`.
- **Push:** this branch (including benchmark report commit) is pushed to
  `origin/WO-DPL-KNOWN-SIZE-FAA` by the coordinator; no merge.
