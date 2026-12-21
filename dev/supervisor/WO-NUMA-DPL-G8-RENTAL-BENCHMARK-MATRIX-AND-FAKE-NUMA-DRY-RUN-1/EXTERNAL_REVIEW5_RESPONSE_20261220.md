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
