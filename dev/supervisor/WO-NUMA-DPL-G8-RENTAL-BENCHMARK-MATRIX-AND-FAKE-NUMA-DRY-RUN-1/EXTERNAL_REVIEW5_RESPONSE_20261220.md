# External review 5 (R5) — dispositions

Remediation of the fifth external review, in three commits on
`WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`:
P0 `527f11bf`, P1 `7cd48998`, P2 (this commit). Every item below was
adjudicated against the code at its site before any change; items that
did not survive adjudication are recorded as declined with the reason,
not silently dropped.

## P0 — correctness, hangs, validity (`527f11bf`)

| item | disposition |
|---|---|
| R5-01 blind pinning | FIXED. Blind DPL no longer pins Python workers (`node_cpus=None` when blind, both NUMA executors). This also closed half-blind Python: the in-process `g_numa_blind` read now falls back to `getenv` (the substrate `get_string_value` stub returns NULL), so engine-side blind pin gates and DPL argv blind agree. |
| R5-02 `-n` in DPL | FIXED. DPL honours `cfg_limit`: limit checks at loop-top, turn-wait slices, pre-read gate, post-read commit gate, capacity wait (sub-cutoff lifetime-bound bypass; past-cutoff clean stop), publish loop top, EOF-flush skip. Join accounting clamps to the published prefix (atomic `published_bytes` is truth). EOF sentinel still published for frontend frontier validation. Verified Bash file and `yes`-pipe `-n 100`: 8/8 each, exactly 100 lines (pipe arm previously hung permanently). |
| R5-03 attach guard order | FIXED. Pre-flight order is state → token → fields; the `src_base` read was removed from the pre-token position. |
| R5-04 len==0 shrink guard | FIXED. The zero-length shrink exemption no longer exempts `claim_base`. |
| R5-05 blind token agreement | FIXED. DPL entry fails closed when the argv blind token disagrees with `g_numa_blind`. |
| R5-06 EAGAIN splice | FIXED. Direct pipe splice retries `EAGAIN`/`EWOULDBLOCK`. |
| R5-07 `_extra_fds` tuple | FIXED. Returns `[]`, not `()` — the tuple made live death-fd enrollment a swallowed `AttributeError` no-op. |
| R5-08 pipe accounting | FIXED. `zc_pipe_chunks` counted per chunk; `direct_refused` is a sticky flag (backup rung stays exercised; `no_splice` latched only when the backup also fails with nothing landed); no private pipe allocated under `pread-v1`. |

## P1 — attestation, attach, protocol parity (`7cd48998`)

| item | disposition |
|---|---|
| R5-09 attestation surface | FIXED. `ring_dpl_launch` prints `zero_copy`/`src_base` and rejects an empty mask; re-init zeroes every attestation word; `fr_py_dpl_launch` zeroes `out[1..13]` on `token==0`; new `fr_py_dpl_launch_ext` exposes the extended fields without touching the frozen 14-word ABI (extern 70→71, documented bump in `test_shim_abi.py`). |
| R5-10 Bash attestation | FIXED. The parser now asserts mode, placement vs the requested blind state, `zero_copy`, and `src_base==0` in addition to fds/global/Q/mask; fields missing from a pre-R5-09 blob extract empty and fail closed. Identity match anchored to the exact line; classify-trace literal fixed; `_frun_complete` gains `--dpl-numa-blind`/`--dpl-zero-copy`. |
| R5-11 Python restart/config validation | FIXED. `_dpl_try_restart` validates infd/outfd/Q/domain/non-empty mask, integer-set node comparison, ext `zero_copy`/`src_base`, and strict `abort_reason != 0`. `_dpl_cfg_from_kwargs` rejects `dpl_q=0/-1/bool`/garbage — decimal strings (`"65536"`, the established API form predating this validation) canonicalize to int. Transfer knobs on a 1-node topology now warn instead of being silently ignored. |
| R5-12 cleanroom validation | FIXED. Spill child validates the full attestation (token/fds/global/mode/mask/ext) and fails closed; parent checks the `fr_py_dpl_frontier` sentinel on clean DPL exit; direct CLI rejects `workers < nodes` under `--dpl-q`. |
| R5-13 EOF eventfd drain | FIXED (scanner pre-flight). The blind drain of `evfd_ingest_eof` in the pre-flight poll loop removed an EOF_PROTOCOL §2 violation (write-once terminal broadcast is never read/drained by waiters). |
| R5-14 shim/init hygiene | FIXED. Domain validation (`blind ∈ {0,1}`, `zero_copy ∈ {0,1,2}`), `out[7]` initialised, and UMA `init_engine` disarms any leaked `FORKRUN_NUMA_BLIND` and raises on `numa_blind=True` (blind is a multi-node DPL placement mode; on UMA it is a caller bug, not a mode). |
| R5-15 Q guard | FIXED. DPL-entry Q clamp mirrors production `FR_MINOR_MASK * min_batch_sz` but fails closed rather than clamping silently. |
| R5-16 lazy `extra_watch` | FIXED. Both streaming sites pass a mutable list that the drain-fork path appends to; the previous snapshot (`[watch] if watch else None`, evaluated before the drain ever forks) made the C-drain reactor wakeup permanently dead. |

## P2 — hardening/cleanup (this commit)

| item | disposition |
|---|---|
| R5-17 `scan_claim_major` publish | DECLINED, with reason. The relaxed store at `forkrun_ring.c` (scanner claim site) is written by exactly one thread per node (one `ring_numa_scanner` per node, claims sequential in that thread), so the published value is monotonic by construction and no CAS-max is needed. Even a hypothetical regression would be conservative (stale-low pin → producer stalls, self-heals on the next claim) — the safe direction for a lifetime bound. No frozen-file change justified. |
| R5-18 `active_waiters` underflow | FIXED. `cleanup_waiter_state()` now decrements with a CAS loop (load; if 0 stop; CAS(v→v−1)) instead of the guarded load-then-subtract whose cross-process race wrapped the gauge to `0xFFFFFFFF` (Track-1 wedge root cause, `TRACK1_SCANNER_WEDGE.md` §3–4). This is the minimal frozen-file follow-up that document proposed; necessity is demonstrated by the measured wrap, not inferred. The shim's popcount mirror remains the competing writer in the Python path and repairs transients at its next transition; the CAS ensures the engine writer can never *create* the wrap. `meta_waiters`/`indexer_waiters` sub sites were audited and left unchanged: each is a single-owner paired add/sub with no competing mirror writer, so unconditional subtract is correct there. |

## Verification

- Substrate + cleanroom launcher rebuilt; CAS loop confirmed in the
  built `libforkrun_python.so` disassembly (`do_lockfree_claim`).
- `test_shim_abi` + `test_recovery_adversarial`: 26 OK.
- `test_dpl_scanner_wedge`: 2 OK (the regression cell for the
  `active_waiters` wrap).
- `test_cleanroom*`: 260 OK. `test_dpl*`: 29 OK (5 skipped).
- P0/P1 suites (recorded in their commits): DPL 29 OK, streaming
  55 OK, cleanroom 260 OK, shim ABI OK.

## Notes / residual

- Bash embedded blobs still refresh through the CI blob PR (not
  auto-merged); per standing owner authorization it may be merged once
  CI/CD passes with no regressions. Local Bash verification of P0/P1
  used a rebuilt test copy only; the shipped blobs in `frun.bash` were
  intentionally not overwritten locally.
- R5-17 was adjudicated from the code sites investigated when the P2
  list was drawn up (the `scan_claim_major` publish and the
  `active_waiters` gauge). If review 5 intended a different R5-17
  site, it is not recoverable from the tree — flag it and it will be
  adjudicated on its merits rather than guessed at.
- No physical-NUMA conclusions are drawn from any of this; the rental
  campaign remains the only source of dual-socket evidence.

## Addendum 2026-12-20 (later) — R5 completion round

A second external review of the P0/P1/P2 state above found the
dispositions incomplete in four areas. All are now closed in
`fix(dpl): R5 completion ...` (this addendum's companion commit);
the criticisms were verified against the tree before acting, and
the maxnode and packing claims were checked against kernel/engine
source rather than taken on trust.

- **R5-13 reopened and completed.** The P1 pass removed two of five
  `evfd_ingest_eof` drains; three remained in
  `distributed_pwrite_lazy.c` (`fr_dist_read_claim`,
  `fr_dist_wait_capacity`, `fr_dist_transfer_pipe_chunk`). All three
  now never drain: the waiter records the observation and drops the
  fd from its own poll set for the rest of the call (50 ms slices +
  loop-top authoritative flag checks bound abort latency; no
  busy-spin, no consumed sibling wakeup). The init-boundary drain in
  `forkrun_ring.c` was adjudicated legitimate (sole owner resetting
  its own eventfds between runs, no live waiter) and annotated.
- **R5-17.1** plain `c->cancelled = 1` stores (4 sites) and plain
  reads under `mu` (3 sites) converted to SEQ_CST atomic
  store/load, matching every other reader.
- **R5-17.2** mempolicy maxnode 64 -> 65 on both set and get paths.
  Verified in kernel `mm/mempolicy.c`: `get_nodes()` decrements
  `--maxnode` before masking, so 64 clears bit 63; 65 -> 64 copies
  exactly one long (no over-read). Node 63 is now bindable.
- **R5-17.3** (`fr_dist_drain_pipe` FIONREAD/read loop): the
  earlier addendum's dismissal was wrong -- corrected here. The
  loop is safe by a private-pipe ownership proof now documented at
  the function: the pipe pair is created inside `fr_dist_executor`
  after every fork of the run, and exactly one thread (its owner)
  ever writes or reads it, sequentially; so `avail` can only
  decrease by the drain's own reads and a blocking read bounded by
  `avail` cannot block or lose bytes. Independently of the proof,
  the try-loop exhaustion path now ends in an explicit final
  FIONREAD empty-check and fails closed (`-1`) instead of the old
  unverified `return 0`.
- **CI gate wiring**: `test_dpl_limit_bash` is now named in the
  sanitizer-validation and python-check ASAN test commands
  (previously only proximity in the tree), making the `-n`
  regression an enforced CI gate rather than a present-but-unrun
  test.
- **R5-17.4** EOF-flush hard poll errors now fail the run closed
  (`fr_dist_fail`, no sentinel publication) instead of breaking out
  as if the flush had succeeded.
- **R5-17.5** DPL condvars now use a `CLOCK_MONOTONIC` attr and the
  timedwait deadline is computed from `CLOCK_MONOTONIC` (wall-clock
  steps can no longer stretch/collapse abort-observation slices).
- **R5-17.6** recognized rung refusals (CFR and file double-splice)
  now latch run-wide even after partial progress; previously only
  `done == 0` failures latched, so a serve-prefix-then-fail rung
  was retried on every chunk and the report over-credited it.
- **R5-17.7** report `transfer` classification now accounts for
  fallback-served bytes on the file ladder as well (e.g.
  `copy_file_range+read(mixed)`), mirroring the pipe branch; the
  report also gains `attach_mode`, `claim_base`, `claim_origin` so
  a restart generation's generation-local counters can never be
  mistaken for a fresh run's.
- **R5-17.8** affinity readback is now exact-equality, not
  subset-only: extra bits after a successful set are a mismatch.
- **R5-18 cleanups**: unreachable `return 0;` after
  `return fr_py_notify_committed(...)` in `_shim.c` removed
  (cppcheck `duplicateBreak`); duplicated `_core_init_engine`
  if/else in run.py's `_init_engine_and_fds` unified into one
  kwargs-built call (grep confirms no second init sequence exists
  at call sites); duplicated identical SIGTERM/SIGINT install
  block in `forkrun_cleanroom.c` removed.
- **Permanent -n coverage**: `python/tests/test_dpl_limit_bash.py`
  drives the Bash DPL frontend (`-n 100`, file and infinite-pipe
  arms) asserting clean termination with exactly 100 ordered lines.
  (`-n` is Bash-only; Python `run()` exposes no limit parameter, so
  coverage lives where the feature lives.)
- **P3 documentation sync completed in the actual docs** (not just
  this response): `ARCHITECTURE.md` (D10 sandbox wording, DPL
  pthreads), `BORN_LOCAL_NUMA.md` (new \u00a76: DPL + four behavioral
  differences), `DESIGN.md` (major_ring 64-bit storage / 42-bit
  packed major + 22-bit minor in `FR_PACK_KEY`, UMA minor
  stamping), `INVARIANTS.md` (`head > min(ready, tail)`),
  `RESILIENCE_PROTOCOL.md` (G3 one-attempt DPL restart; D10 Layer-2
  wording), `SECURITY.md` (new residual #5: G3 memfd-reuse proof),
  `SHAPES.md` (DPL pthread sharing is TSan-visible); `DOCS_ALL.md`
  twins updated in lockstep.

Verification for this round is recorded in the companion commit
message (suites + rebuilds). Physical NUMA validation remains not
performed; this closes the pre-rental code/documentation checklist
the second review enumerated.

## Addendum 2026-12-20 (third review, gauntlet) — read-ahead + attestation parity

- **H1 unbounded read-ahead (fixed).** Single-flight publication
  removed the accidental throttle: non-walker executors returned
  from `publish_locked` and kept materializing. Executors now wait
  before `fr_dist_alloc_claim`, under `mu` on `cv_publish` (50 ms
  CLOCK_MONOTONIC slices, broadcast per `next_publish` advance),
  while `next_claim - next_publish >= W = global_nodes*L +
  num_executors`. The head claim is always already allocated, so
  the walker can never be window-starved. Peak read-ahead is
  tracked (`max_read_ahead_claims` in the report) and pinned by
  `test_dpl_window.py` (SIGSTOP-all-but-ingest-host stall).
- **`-n` off-by-one (fixed).** `fr_dist_limit_reached` used
  `issued > co`; production parity is `>=` (claim `co` is now never
  allocated/read, so pipes no longer lose a quantum past the limit).
- **Bash fail-open attestation (fixed, highest priority).**
  `DPL_REQUESTED` is recorded at launch (stock and wrapper paths);
  on clean exit `REQUESTED && !LAUNCHED` is fatal, and the frontier
  check runs whenever DPL was requested. Attested Q/mask are now
  COMPARED against the captured request (exact Q, set-compared
  mask) before adoption for attach.
- **Python fresh-run attestation (fixed).** `_dpl_attestation_ok`
  extracted as the single validator shared by restart and the
  clean-exit path in `_poll_ingest_once`.
- **pread-v1 (completed).** Rejected at DPL entry for non-regular
  input (was silently read_claim while reporting pread_only);
  `--dpl-pread` added to Bash (token `pread-v1`, expected attested
  zero_copy=2) and cleanroom (code 2; Python cleanroom envelope now
  transports it instead of declining).
- **Cleanroom _ext (fixed).** Missing `fr_py_dpl_launch_ext` now
  fails closed instead of skipping zero_copy/src_base checks;
  Q compared numerically when supplied. Timing disposition: the
  spill-child check runs after `p_dpl_ingest` returns, but on
  mismatch it converts the child to failure and the supervisor
  aborts the job -- no output is trusted, so the outcome is
  fail-closed even though not early.
- **EPERM degradation (fixed).** New attestation word
  `dpl_launch_degraded` (ext[16], also printed by
  `ring_dpl_launch`) set on the EPERM mempolicy path, plus
  `placement_degraded` in the JSON report. Mode code stays 1
  (aware attempted) but degradation is now visible everywhere.
- **fd reset (documented).** Bash help + RESILIENCE note: DPL
  resets a regular-file fd to byte 0 at entry (shared OFD side
  effect; final position is mode-dependent). Identity probes no
  longer gate restart eligibility on the inherited offset
  (origin is 0 by the reset semantics), in both `ring.c` and the
  shim.
- **CLAIM parsing (fixed).** Unparseable `FORKRUN_NUMA_INGEST_CLAIM`
  / Q argv now fails closed instead of silently defaulting to 2MiB.
- **Byte counters (added).** `zc_cfr_bytes`, `zc_splice_bytes`,
  `zc_pipe_data_bytes`, `zc_fallback_bytes` alongside the existing
  chunk counters.
- **Restart-on-signal-death (documented)** in RESILIENCE_PROTOCOL.
- **DZC pipe benchmark**: deferred to the rental campaign by
  design -- direct splice removes a leg but the turn still spans
  the copy; fake-NUMA pipe numbers are not evidence either way.
  No code change.
