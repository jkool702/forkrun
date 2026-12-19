# Single-file review response (2026-12-18, review of distributed_pwrite_lazy.c only)

Reviewer had only `distributed_pwrite_lazy.c`. Claims needing other
files were verified against the full tree. Dispositions:

## Confirmed and fixed

- **ZC inherited-offset bug (their Bug #1).** Real. ZC used
  absolute offsets from 0 with `total = st_size`; the shell idiom
  `{ read hdr; frun …; } <file` would re-ingest the header in ZC
  mode only (non-ZC `read()` honors position; Bash itself seeks fd0
  and restores, frun.bash:1429ff). Fix: capture `src_base =
  lseek(SEEK_CUR)` at init for regular files, `total = size -
  base`, source offsets `base + raw_off`, memfd offsets unchanged.
  Attach forces base 0 (identity origin==0 contract). Regression
  test `test_inherited_offset_honored`.
- **Admission wake-index bug.** Real — introduced by the previous
  review's co-poll fix (`pf[np-1]` targeted the EOF slot, deadening
  the wake drain). Fixed by recording `i_wake` explicitly. Caught
  by this reviewer; credit where due.
- **Admission pile-up / predicate flips without tokens.** Partially
  real: multiple parked walkers do thunder on one semaphore token,
  and F-NUMA1 flips (indexer_major advance) don't all fire
  `evfd_chunk_done` (verified: writers are scanner-claim
  forkrun_ring.c:4784, production pre-seed :3167, fire-alarm blast
  :2020). Fixed with bounded 50ms poll slices mirroring the
  cv_input parity-1 slices — every park now rechecks within 50ms
  regardless of tokens, closing both the herd latency and the
  theoretical tail hang. (Did not implement reviewer-suggested
  walker election: with bounded slices the election buys CPU, not
  correctness, and adds a new synchronization invariant.)
- **Two cancel-without-wake paths.** Real (poll hard-error return;
  `target<0` in publish). Both now set cancelled *and* write the
  wake pipe; the publish one also broadcasts `cv_input`.
- **`fr_dist_pwrite_full` uncancellable.** Real. Now
  `fr_dist_pwrite_full_ctx` with cancellation checks in ENOSPC/EAGAIN
  retries (returns -2; caller fails the run).
- **Short mid-stream ZC claims.** Real. Commit-time invariant:
  `len < want && raw_off+len < total_known` => fail closed
  (source shrank / rung mis-served), regular files.
- **Attach attestation continuity (probe 5).** Real. Attach
  preflight now compares mode_code, Q, mask, global nodes, and
  zero_copy against gen-1 attestation, fail-closed. `zero_copy`
  now attested (`dpl_launch_zero_copy`, one additive word).
- **Hunch 1 experiment accepted:** `pread-v1` token — parallel
  explicit-offset pread with rungs pre-latched (implemented via
  existing ZC path, counted separately: `pread_only` in report).
  Python `dpl_pread_only=True` (single `_dpl_cfg_from_kwargs`
  site; mutually exclusive with `dpl_zero_copy`; cleanroom
  declines it — no launcher token — in-process serves it).
  The "ZC-file likely slower than parallel pread on cold cache"
  prediction is now directly measurable on rental.
- **`F_SETPIPE_SZ` unchecked (Hunch 2).** Now checked (loud log on
  failure) and actual size recorded as `zc_pipe_bytes` in report.

## Accepted as analysis (no code change)

- **Hunch 2 / pipe-ZC serial ceiling:** true by construction (turn
  held across both splice legs). Hybrid (release turn after leg 1)
  is a real redesign; noted for rental measurement, not implemented
  blind. Plain-DPL pipe path remains the control arm.
- **splice_mu across file->pipe on cold cache:** true; that's why
  pread-only exists now as the comparison arm.
- **THP via pwrite:** hypothesis stands; diag pack now records
  `ShmemHugePages` so rental can A/B it.
- **Slow-pipe stall to Q:** true, inherited fixed-slot contract
  (production ingest has the same 2MiB quantum; Q is the knob).
- **Unknown-size 2^20-claim cap:** true (~2TiB at default Q);
  documented limit.
- **EPERM attested as mode 1:** accurate; the degraded state is in
  the JSON report (`mempolicy_ok=0`, attempts/success counters),
  which is the rental-facing record. A shared-state degraded bit
  would be written *after* attestation token release (setup runs
  after launch attestation) — racy by construction; deferred with
  this reasoning rather than added half- coherently.
- **Restart fencing (probe 3):** mitigated by frontend contract —
  attach is triggered only after observed reap (Python reactor
  death-pipe classification; Bash post-reap handler), so a
  STOP'd-but-alive predecessor cannot be in the attach window.
  Epoch word remains a possible hardening, not needed for the
  current trigger discipline.
- **Probe 2 sole-reader question:** answered — `evfd_chunk_done`
  writers are scanner-claim, production pre-seed (skipped under
  DPL attach/fresh dispatch), and the fire-alarm blast; DPL reads
  one token per wake and *rechecks predicates*, so token theft
  costs at most one 50ms slice now.

## Rejected

- **"Bash/Cleanroom may not validate mode_code as closed set"**
  (probe 5 tail): verified — engine reader `ring_dpl_launch_main`
  rejects `mc<1||mc>2` (forkrun_ring.c:10762); Python restart
  compares attested mode to requested. Covered.
- **Walker-election fix** (see pile-up): superseded by bounded
  slices; election adds invariant risk for no correctness gain.

## Evidence

- `test_inherited_offset_honored` (new), full DPL suites 29 OK,
  soak 300/300, report alignment verified by hand (zc/pread/copy
  arms all exact with correct fields). One self-inflicted report
  format misalignment during this change was caught by inspecting
  output — arguments and format string now match; the analyzer's
  rung accounting reads the corrected fields.
