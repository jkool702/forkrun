# WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1 — final report

```text
Overall: [PRE-RENTAL READINESS ESTABLISHED]
```

No physical-NUMA rental was run or authorized. All measurements
are fake-NUMA (`numa=fake=4`) functional/protocol evidence.
NUMA-blind mode is a **control measurement** (isolating
distributed-scheduling benefit from locality benefit); it is not
a statement about the final DPL architecture.

## Commits (each pushed + verified HEAD == upstream == remote)

| Commit | Contents |
|---|---|
| `04d0dddc` | starting HEAD (G8 final package, entry gate) |
| `ad9ed00d` | Track 1: bounded claim drain fix + wedge regression test |
| `430a7d4a` | Track 2A: authoritative release-check disposition |
| `b06c55ef` | Track 2B: Stage0 tree landed byte-for-byte + runner default |
| `04ed5d3d` | Track 3: NUMA-blind DPL (Bash/Python/cleanroom) + manifest arm |
| `9fe11d55` | Track 4: historical ML tier (verbatim bench) + DPL-adapted cell |
| `d675af76` | Track 3 test hardening (role-free affinity assertion) |
| this commit | final report package (docs only) |

## Track dispositions

- **Track 1 scanner wedge: [PASS]** (`TRACK1_SCANNER_WEDGE.md`).
  Reproduced live (7 wedges/~57 reps of the exact G8 cell shape),
  root-caused from shared-state + fdinfo + strace evidence:
  `active_waiters` underflows to ~2^32 (engine guarded
  `fetch_sub` racing the shim mirror across processes), the
  scanner deposits ~4×10⁹ semaphore wake tokens in one commit
  (observed eventfd-count 4,140,664,346), and the shim's
  drain-to-EAGAIN claim wait traps workers reading one token at
  a time while the scanner's flush wait needs their `read_idx`
  progress. Fix: single-read drain per wake in
  `fr_py_claim_wait_poll` (shim-only; mirrors the engine's own
  overshoot drain). Regression test fails on the pre-fix
  substrate (rep 1) and passes 30/30 post-fix; repro loop
  40/40; G7A soak 20/20 (fresh G6 artifacts); no leaked
  processes.
- **Track 2A release gate: [PASS]** (`TRACK2_RELEASE_STAGE0.md`).
  Authoritative intended invocation
  (`python3 python/release_check.py`) on clean trees:
  **EXIT=0, ALL CHECKS PASSED** — run at Track 2A and again at
  the cross-track gate (`d675af76`, log in WO dir + cross run).
  The G8 "remains red" note was stale: the changelog heading
  was finalized since, and the nested full suite is green.
  Two designed SKIPs (tag-freedom, release bundle) are not
  failures. No gate weakening.
- **Track 2B Stage0 landing: [PASS]** (same file). Complete
  `stage0/` tree (127 files) imported byte-for-byte from
  `acdfa285` (empty diff vs source; tree hash `5e0579c1…`
  identical at HEAD). No dependencies outside `stage0/`; all
  variants build in-tree Makefiles; G8 runner now defaults to
  the in-repo tree and smoke-ran 5 stage0 cells valid.
  The G8 rental precondition is satisfied for any future
  commit descending from `b06c55ef`.
- **Track 3 NUMA-blind DPL: [PASS]** (`TRACK3_NUMA_BLIND.md`).
  Full placement audit; blind mode skips executor
  affinity+mempolicy and scanner/indexer/worker pinning while
  preserving shard ownership/publication/restart exactly.
  Bash (`--dpl-numa-blind`), Python (`dpl_numa_blind=True`),
  and cleanroom (`--dpl-blind`) parity with attestation
  mode_code 2; loud rejection of unsupported combos. Minimal
  frozen-engine change (one global, init env read, three pin
  gates, attestation accepts mode 2) established as necessary:
  pins are engine-internal with no disable knob, and poisoning
  the logical→physical map breaks worker node resolution.
  Manifest carries 4 paired blind twins (146 cells); rental
  runbook documents the aware-vs-blind paired protocol.
- **Track 4 historical ML tier: [PASS]**
  (`TRACK4_HISTORICAL_ML_BENCHMARK.md`). Original benchmark
  recovered in-tree (`bench_ml_pipeline.py` + `time_it`
  warmup=1 median-of-3 in-process `map()` timing), executed
  verbatim via its own CLI in isolate-child form — bench files
  untouched, hashes recorded per run. Results (5M records,
  w28, medians): aware light 1321, medium 1424, heavy 1435,
  yyjson 2344 MB/s; DPL-adapted cell (labeled adaptation:
  map kwargs injected, bench untouched) within noise.
  In-process timing is the headline; wrapper wall (~118 s,
  import-dominated) is metadata only.

## Cross-track gate (§5)

- Release gate: **EXIT=0 ALL CHECKS PASSED** at `d675af76`
  (full nested suite incl. all new tests; frozen check green
  because HEAD commits after Track 3 touch no frozen files —
  the Track 3 commit itself is the single documented,
  justified exception, see TRACK3).
- Bash suite `UNIT_TESTS/test_frun.sh`: **100/100**.
- Python targeted suites: cleanroom NUMA (31), cleanroom (79),
  DPL frontend parity (8), NUMA recovery (8), exactly-once (9),
  shim ABI (5, census 70), dispatch single-source (2),
  wedge soak (2), blind (4) — all green (also inside the
  release gate's nested full-suite run).
- G7A over-claim soak: 20/20, no leaks. Wedge repro loop:
  40/40 post-fix vs ~12%/rep pre-fix.
- Artifact integrity: loadables rebuilt with workflow flags
  (FRESH-OK ×4), embedded blobs VERIFY-OK ×3, manifest
  regeneration deterministic (148 cells, no diff).
  G8-era `ARTIFACT_MANIFEST.json` hashes describe G8-era
  binaries and are superseded by the Track 1/3 rebuilds
  (current substrate/loadable hashes are in the track
  reports); embedded==libs consistency is the live invariant
  and holds. Other-arch loadables remain CI-owned stale
  (pre-existing G7C state, unchanged).

## SSoT summary

- **Claim-drain bound** (Track 1): authoritative implementation
  is the single-read drain in `fr_py_claim_wait_poll`
  (`_shim.c`), mirroring the engine overshoot drain; all shim
  claim waits (Python + cleanroom worker loops) route through
  `fr_py_claim`. No second drain-to-empty site remains on
  semaphore mode (init-time drains are the only others, on
  fresh counters).
- **Blind eligibility** (Track 3): one cfg constructor
  (`_dpl_cfg_from_kwargs`) consumed by map(), stream(), and the
  cleanroom dispatch guard (`_cleanroom_dpl_servable`, extended
  orthogonally); one init site (`init_engine`) arms the flag;
  one engine global gates all pin sites. Attestation mode
  expectation derives from the same cfg at restart validation.
- **ML tier timing** (Track 4): the bench's own `time_it` is
  the single timing authority; the wrapper/runner never
  re-time or substitute wall clock for the headline.

## Residual qualifications

1. The `active_waiters` underflow race itself remains in
   frozen engine code (`cleanup_waiter_state` check-then-act);
   bounded drains neutralize it (one inflated token deposit,
   mirror repairs the gauge). Proposed follow-up: atomic
   CAS-decrement-if-positive in `cleanup_waiter_state`.
2. Aware-mode pinning is affinity-indistinguishable from blind
   on this fake host (every node's cpulist is 0–27); rental
   hardware will show distinct masks. Blind semantics are
   proven here by report fields + attestation + role-free
   mask equality.
3. Cleanroom DPL remains fresh-only v1 (no G3 restart in the
   launcher) — unchanged from G8, orthogonal to blind.
4. The Track 3 frozen-engine diff (5 flagged sites) means
   `check_engine_frozen` is red only at that one commit by
   design; every later HEAD is green.
5. Scanner-wedge regression test is a 30-rep soak (~60 s in
   the suite; 10 GiB tmp corpus, skipped if tmp space short).

## Rental boundary

Repository + runbook are ready for a separately authorized
rental campaign: THP tier first (runbook §5), aware/blind DPL
twins paired under identical conditions, Stage0 from the
in-repo tree, historical ML tier as maximum-throughput
reference. No rental was executed under this work order.
