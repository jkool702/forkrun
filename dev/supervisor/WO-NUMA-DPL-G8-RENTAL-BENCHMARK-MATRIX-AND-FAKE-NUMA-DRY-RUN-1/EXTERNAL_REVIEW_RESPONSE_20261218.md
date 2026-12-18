# External review response (2026-12-18, reviews of 258517fb)

Two independent external AI reviews of the DPL/DZC implementation.
Every finding was verified against source before action. Dispositions:

## Accepted and fixed

- **R1-F1 (High): DZC pipe fallback loses bytes.** Confirmed:
  `fr_dist_transfer_pipe_chunk` second-leg failure at `pushed==0`
  called `fr_dist_read_claim(c, staging, want)` after the first
  splice had already consumed `n1` bytes into the private pipe —
  the read then started *past* them. Fixed: recover exactly `n1`
  bytes from the private pipe into `staging[0..n1)`, then read the
  remainder from the source; failure to recover fails closed.
- **R1-F2 (High): DZC file splice residue contaminates later
  chunks.** Confirmed: second-leg failure left `n1-pushed` bytes in
  the reused per-executor pipe; the next chunk's pipe->memfd splice
  would drain them at the wrong offset (or block on a full pipe).
  Fixed: `fr_dist_drain_pipe()` (FIONREAD-bounded) discards residue
  on every second-leg failure before reuse; the pread tail re-reads
  the same range.
- **R2 admission co-poll.** Partially as stated: `pull_fire_alarm`
  blasts *both* `evfd_chunk_done` and `evfd_ingest_eof`
  (forkrun_ring.c:2019-2020), so wakeup was not entirely absent —
  but `fr_dist_wait_capacity` drained the chunk_done token on
  every wake, so an abort blast co-arriving with a progress wake
  could be consumed unseen. Fixed: co-poll `evfd_ingest_eof`,
  return -1 on abort **without draining it**, mirroring
  `fr_dist_read_claim` parity-1 semantics.
- **R1-F4 cancellation in retry loops.** Added
  `fr_dist_transfer_cancelled` checks to all ENOSPC/ENOMEM sleep
  retries in both transfer functions.
- **R1-F6 report accounting.** Mixed chunks (splice/CFR prefix +
  read/pread tail) now credit both rungs plus the fallback counter;
  `set_mempolicy_success_total` split into honest
  `set_mempolicy_attempts_total` + `set_mempolicy_success_total`
  (EPERM case counts as attempt, not success); header written once
  (sp computed first, no rewind-rewrite).
- **R1-F8 Bash Q default.** `frun.bash` DPL_Q default 4096 -> entry
  unset (C default 2MiB), matching Python's empty->C-default path;
  UNIT_TESTS copies updated. (Bash restart already overwrites
  DPL_Q from attestation at frun.bash:2622, so restart was safe;
  fresh-launch defaults were the mismatch.)
- **R2 nits.** `MPOL_BIND` fallback 1 -> 2 (was masked by
  ring.c's own correct define; latent trap removed);
  `get_mempolicy` readback now compares the nodemask, not only the
  mode; deleted dead `fr_dist_read_full` (zero callers; its EAGAIN
  spin was latent); briefing fetch-add -> bounded-CAS wording.

## Accepted, documented, not (yet) fixed

- **R1-F5 cleanroom attach parity.** Correct: launcher is
  fresh-only (its comment at forkrun_cleanroom.c:233 already said
  so). Architecture briefing corrected; attach-in-launcher remains
  future work (in-process reactor is the supervised path).
- **R1/R2 attestation completeness.** Verified matrix: Python
  restart validates token+mode_code+mask+global_nodes+identity
  but NOT infd/outfd/Q against launch capture (it reuses attested
  Q/mask for the replacement call, so a mismatch would silently
  run at attested values rather than requested ones — bounded
  harm, but R1 is right that it should compare-and-reject).
  Bash validates infd/outfd/global_nodes/nonempty Q+mask but not
  mode_code vs requested placement. Hardening both is tracked as
  follow-up; neither can produce wrong *output* (identity/frontier
  checks still gate data), so not rental-blocking.
- **R2 ordering coupling under consumer skew** (global frontier
  advances at slowest node's rate): inherent to claim-order
  publication (indexer needs it); the rental manifest's
  asymmetric cells measure it. Accepted as stated.
- **R2 `fr_py_abort` wake claim:** verified — `fr_py_abort()` calls
  `pull_fire_alarm()` which blasts both eventfds, so the admission
  wait did wake on abort until the token-theft subtlety above;
  the co-poll closes it structurally.

## Rejected / not triggered

- **R2 staging-tail alignment worry:** every fallback `pread`s
  directly into `staging[0..]` at `raw_off+done`, so
  `staging[0..len-copied)` holds exactly the tail bytes; the
  commit `pwrite(staging, len-copied, raw_off+copied)` is aligned.
  The real defect was pipe residue (R1-F2), now drained.
- **R2 hand-waved "external abort does not wake admission":**
  overstated (see above); the narrower token-theft issue was real
  and is fixed.

## Evidence

- New `python/tests/test_dpl_zc_fault_injection.py`: LD_PRELOAD
  faults every Nth pipe->memfd splice (EINVAL), file arm
  every={1,2,3} + pipe arm every={1,2}, byte-exact (multiset for
  unordered stream). **Mutation-checked**: reverting both fixes
  fails both arms; restored fixes pass.
- Full DPL suites: 28 tests OK (discover `-p test_dpl*.py`),
  soak spot-check 300/300 exact, Bash DPL+ZC smoke byte-exact at
  Q=2097152.
- Engine's own `ring_copy_main` checked for the same class: it
  uses CFR->sendfile (offset-tracked, no private pipe) ->bounce
  read/write; no shared-pipe reuse, no analogous residue.
