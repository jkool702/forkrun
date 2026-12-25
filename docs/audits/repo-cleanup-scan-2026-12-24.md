# Repository Cleanup Scan — Duplication & Implementation Consistency Audit

- **Work order:** WO-REPO-CLEANUP-SCAN-1 (read-only audit; no source changes authorized)
- **Branch:** `WO-REPO-CLEANUP-SCAN-1`, created from `90b4e5d66539bf68d1508967f26fe4aa941e159a`
  (`bench(ml): rayfast line-aligned chunks + fresh forkrun-vs-ray numbers`)
- **Starting state:** clean working tree, `HEAD == upstream == remote` verified before branching; no unpushed commits.
- **Date:** 2026-12-24
- **Protected files inspected read-only:** `forkrun_ring.c`, `forkrun_substrate.h`, `substratestubs.c`,
  `stage0/dist_ingest/*` (no `forkrun_ring.h` exists in tree).

## 6.1 Executive summary

The repository is **substantially more consolidated than its size suggests**, and the Python
frontend — the area of greatest concern — is already organized around single-source helpers for
its most correctness-critical rules. The block-level scanner (`tools/ssot_scan.py`, 1906 blocks
in `python/forkrun`) finds only **8 repeated groups at ≥250 canonical chars**, all of them
1–2-statement `try`/`if` blocks; an AST normalized-hash pass over functions ≥12 lines finds
exactly **2 duplicate groups**, both nested closures inside `run.py` executors (Finding F-01/F-02).
The historically expensive duplications (helper-death excuse rule at ~27 sites, dispatch kwarg
bundles at 14 sites, collect logic at 10 sites) have already been centralized and are pinned by
architecture tests (`test_helper_death_excuse.py`, `test_dispatch_single_source.py`).

The real remaining duplication is **structural, not textual**:

1. **Executor scaffolding in `run.py`** — ~10 executor functions (300–560 lines each) each carry
   their own nested `_fork_workers` / `_maybe_fork_workers` / `_watch_scanner` closures and
   supervision-loop glue, even though the underlying decisions (`_fork_timing`,
   `_helper_death_excused`, `collect_records`) are already single-sourced. (F-01, F-02, F-08)
2. **Worker-loop bodies in `_shim.c`** — five C loops (splice/plugin/plugin-NUMA/UDF/spawn) plus
   the Python loop in `_worker.py` all implement the same claim → invoke → complete/escrow/abort
   ladder, differing only in the invoke body. (F-04)
3. **DPL attestation validation in three languages** — Python, Bash, and the cleanroom each
   re-derive "attested matches requested" including a hard-coded Q-clamp magic number
   (`4194303`) that is owned by the engine (`FR_MINOR_MASK * min_batch_sz`). (F-05, F-06)
4. **Python ingest spill** — `_ingest_copy_loop` remains a Python-owned copy loop where a C
   implementation (`ring_copy_main`) exists; a previous routing attempt was reverted for data
   loss and the correct order of operations is documented in MEMORY.md. (F-03)

No P1 (correctness-critical, fix-now) findings: nothing found is a live correctness defect.
All recommendations are P2/P3 consolidations suitable for small follow-up work orders.
Areas already correctly centralized are listed in §6.6 and should not be re-refactored.

## 6.2 Repository implementation map

| Layer | Principal files | Owns (by evidence) |
|---|---|---|
| Native engine | `forkrun_ring.c` (10,847 lines), `distributed_pwrite_lazy.c` (2,703) | Ring claim/publish/ack, scanner/pre-flight, `ring_copy_main`, `ring_order_main`, DPL executors/transfer ladder (`copy_file_range`→splice→pread/pwrite), Q clamp + attestation publication, blind-mode gates |
| Shim / substrate ABI | `python/forkrun/_shim.c` (5,891) — textually `#include`s `forkrun_ring.c` | `fr_py_*` exports: claim/complete (`fr_py_claim`, `fr_py_complete`), C worker loops, `fr_py_drain_loop`, `fr_py_orderer`, `fr_py_dpl_launch[_ext]`, copy helpers (`fr_py_copy_range`, `fr_py_spill_sequential`) |
| Bash frontend | `frun.bash` (3,608) | Argument parsing/defaults, engine init, scanner/worker/orderer subshell wiring to the same `ring_*_main` entries, DPL launch + attestation parsing (string form) |
| Python frontend | `python/forkrun/run.py` (13,323), `_worker.py`, `_reactor.py`, `_executor_core.py`, `_reassembly.py`, `_bindings.py`, `_childreg.py`, `_signals.py` | API surface (`map`/`stream`/`run`/`sweep`), session lock, dispatch bundles, supervision (reactor/plain), Python worker loop for in-process UDFs, drain/pump, collect, cleanroom launcher plumbing |
| Cleanroom launcher | `forkrun_cleanroom.c` (4,310) | Out-of-process execution replica of the C loops; own DPL attestation validation; opt-in envelope enforced Python-side in `run.py` (`_cleanroom_eligible`) |
| Tests | `python/tests/test_*.py` (150 files), `UNIT_TESTS/`, Bash suites | Behavioral parity + architecture invariants (`test_dispatch_single_source.py`, `test_helper_death_excuse.py`, `test_shim_abi.py`, `test_dpl_frontend_parity.py`) |

Key structural fact: the shim does not fork the engine — it `#include`s it — so
"Python reimplements the engine" findings must distinguish (a) Python calling shim
wrappers around engine entries (correct delegation) from (b) Python-owned loops that
shadow an existing engine entry (F-03, F-04).

## 6.3 Findings catalog

### F-01 — `_maybe_fork_workers` nested closure ×4 — D3, P2, High confidence

- **Locations:** `python/forkrun/run.py:7364` (`_execute_ingest_stream`),
  `:7857` (`_execute_ingest_locked`), `:10629` (`_execute_ingest_reactor_locked`),
  `:11167` (`_execute_ingest_stream_reactor`).
- **Equivalence:** all four bodies are the same decision — consult `_fork_timing`, return
  on `_FORK_HAVE`/`_FORK_WAIT`, set the stall flag, call the local fork function. The AST
  normalized hash matches them pairwise. Differences are incidental: state storage
  (`state[...]` dict vs `nonlocal stall_forked` vs `fstate[...]`) and fork callee name
  (`_fork_workers` vs `_fork_workers_now`).
- **Canonical target:** `_fork_timing` (already single-sourced, `run.py:6111`). A small
  factory/parameterized helper taking `(fork_fn, get_state, set_stall)` wrappers would
  collapse the four closures. Per SSoT.md the decision is already centralized; only the
  closure plumbing is duplicated.
- **Risk:** low-medium — closures capture different executors' locals; mechanical extraction
  must preserve exactly which variables are mutated.
- **Validation:** existing streaming/ingest test suites (slow-producer fork-timing cases),
  plus ssot_scan group disappearance.

### F-02 — `_watch_scanner` nested closure ×2, byte-identical logic — D1/D3, P2, High confidence

- **Locations:** `run.py:9199` (in `_execute_reactor_locked`) and `run.py:10295`
  (in `_execute_streaming_reactor`); 27 lines each, AST-hash identical. Both call
  `_scanner_watch` (`run.py:6143`), consult `_helper_death_excused` **before** `fr_py_abort`
  (correct §4.1 order), and raise the same `RuntimeError`.
- **Canonical target:** a module-level helper returning the new `(scan_pid, scan_rc)` pair
  (the only reason it is nested is `nonlocal` mutation). Callers keep their own
  `reactor_run`/`reactor_loop(service=...)` wiring.
- **Risk:** low — pure extraction, no hot path.
- **Validation:** reactor tests; `test_helper_death_excuse.py` census must still pass
  (the consult moves into the helper — the architecture test counts sites structurally,
  so verify it recognizes the new shape).

### F-03 — Python ingest spill vs C `ring_copy_main` — D5, P2, High confidence (blocked, do not naïvely swap)

- **Locations:** Python `_ingest_copy_loop` (`run.py:4388`) and its executor call sites vs
  engine `ring_copy_main` (`forkrun_ring.c`, reached from `_shim.c` comments at :1250).
  Bash already delegates to `ring_copy` (`frun.bash`).
- **State of play:** `_spill_to_memfd` (`run.py:3885`) is already correctly layered —
  `fr_py_copy_range` (kernel) → `fr_py_spill_sequential` (C) → Python read/write loop as
  last resort. The remaining Python-owned loop is the *streaming ingest* path.
- **Why it is still open:** MEMORY.md records a landed-then-reverted attempt
  (`fr_py_ingest_copy` + gate relaxation) that passed 667 tests but silently lost
  9,839 records: `ring_copy_main` sets `ingest_complete` unconditionally on loop exit,
  including on abort/limit/short-copy breaks, so it does not mean "source drained."
  A correctness check may only be relaxed on a signal whose setting condition has been read.
- **Consolidation target (ordered):** (1) a truthful drained signal from `ring_copy_main`
  (e.g. publish `total_moved` vs source size, or non-zero return unless drained) +
  gate/`_watch_helper_deaths` tolerance for completed ingest; (2) only then route the
  Python spill through C. This is a two-step work order, not a cleanup edit.
- **Risk:** high if reordered (silent short reads — the exact failure already observed).
- **Validation:** `test_memory_bounded`, `test_pipe_auto_streams`, streaming suites,
  plus the 600/1000-run tail-loss harnesses in `python/benchmarks/tail_loss/`.

### F-04 — Worker-loop ladder implemented six times — D2/D3, P2, High confidence

- **Locations:** Python `_worker._run` (`_worker.py:450`, ~600 lines) and C loops in
  `_shim.c`: `fr_py_worker_splice_loop` (:3492), `fr_py_worker_plugin_loop` (:5260),
  `fr_py_worker_plugin_loop_numa` (:5423), `fr_py_worker_udf_loop` (:5569),
  `fr_py_worker_spawn_loop` (:5749). The UDF loop's own header (:5447) states the shape:
  "splice / plugin / spawn / fallow all share one shape — claim, poison/sentinel handling,
  invoke, then `fr_py_complete` / `fr_py_escrow_deposit` / `fr_py_abort` — and differ only
  in the invoke body."
- **Equivalence/differences:** claim via `fr_py_claim`, poison counting + trap-notify,
  `on_error` ladder (retry/skip/fail-fast), sentinel handling, and completion via
  `fr_py_complete` are re-implemented per loop; invoke bodies genuinely differ
  (splice to out_fd, plugin argv exec, Python callable via `fr_udf_call_fn`, spawn pump).
  The Python loop additionally handles in-process lambdas/pickled payloads that cannot
  enter C at all (see §6.6).
- **Canonical target:** a C-side common skeleton (claim/poison/complete ladder) with a
  per-loop invoke callback — the header comment at `_shim.c:5447` already argues the
  loops were kept separate to avoid meaningless parameters; a consolidation proposal
  must answer that argument, not ignore it. The Python loop should remain Python-owned
  for in-process UDFs.
- **Risk:** high — hottest path in the system; any change requires benchmarking and the
  full exactly-once/resilience suites. Value is drift reduction across loops, not speed.
- **Validation:** `test_exactly_once.py`, resilience headline/MTBF suites, plugin/spawn
  suites, paired A/B benchmark ≥2 s/run per repo measurement rules.

### F-05 — Q-clamp magic number `4194303` hard-coded in three frontends — D4, P2, High confidence

- **Locations:** canonical rule `distributed_pwrite_lazy.c:2305`
  (`qbound = FR_MINOR_MASK * min_batch_sz`, clamp + attestation comment :2295-2301);
  copies at `python/forkrun/run.py:9746` (`_att_q % 4194303 == 0`),
  `frun.bash:2668` (`_ing_aq % 4194303 == 0`), `forkrun_cleanroom.c:3274`
  (`abuf[4] % 4194303ull == 0`).
- **Impact:** if `FR_MINOR_BITS` ever changes, the engine clamp changes silently and all
  three frontend validators drift simultaneously (attested Q rejected as forgery, or
  worse, a forged multiple accepted). This is the classic SSoT §2 failure: a fix to the
  rule must land in four places.
- **Canonical target:** engine-owned — expose the clamp bound (or accept-and-report the
  clamped value) through the existing attestation surface (`fr_py_dpl_launch_ext`
  precedent: new fields go in `ext`, frozen 14-word ABI untouched), or at minimum pin
  the constant with an architecture test the way `test_shim_abi.py` pins extern counts.
- **Risk:** low for the pin-test variant; medium for an ABI addition (needs
  `gen_shim.py` regen + justification per repo rules).
- **Validation:** `test_dpl_q_sentinel.py`, `test_dpl_frontend_parity.py`.

### F-06 — DPL attestation validators triplicated across languages — D4/D7, P2, Medium confidence

- **Locations:** Python `_dpl_attestation_ok` (`run.py:9714`, itself correctly shared by
  the restart and clean-exit paths via `_poll_ingest_once`); Bash inline block
  (`frun.bash:~2657-2695`, string parsing of `DPL_LAUNCH_V1`-style attestation);
  cleanroom C (`forkrun_cleanroom.c:~3274`, ext required, Q numeric compare).
- **Equivalence/differences:** all three must verify mode (aware/blind), fds, Q (with
  F-05 clamp rule), global node count, selected-node mask vs *requested* set, transfer
  variant, and `src_base == 0`. Strictness differs in texture: Python additionally
  rejects mask bits outside the global domain and `ext[15] != 0`; Bash set-compares
  sorted CSVs; cleanroom *requires* `_ext` (fail-closed where Python tolerates its
  absence for older substrates). These differences are plausibly intentional
  (substrate-version tolerance differs per frontend) but are documented nowhere as a
  single rule.
- **Canonical target:** not one implementation (three languages, three transports:
  uint64 array / log string / launcher words) — a single written rule + a parity test
  matrix asserting each frontend accepts/rejects the same attestation corpus.
  `test_dpl_frontend_parity.py` is the natural home.
- **Risk:** low (test/spec work). **Validation:** that suite + `test_dpl_numa_blind.py`.

### F-07 — `_bindings.py` optional-symbol prototype blocks — D1, P3, High confidence

- **Locations:** `python/forkrun/_bindings.py` — ssot_scan groups of 7+5+4+4 copies of
  1–2-statement `try: lib.fr_py_*.argtypes/restype = ... except AttributeError: pass`
  at :152, :242, :248, :254, :260, :267, :290, :311, :316, :322, :328, :351, :409,
  :488, :494, :500, :506, :513.
- **Canonical target:** a table-driven `_optional(lib, name, argtypes, restype)` helper.
- **Caveat:** the explicit per-symbol blocks double as documentation of the ABI surface
  (each carries a W-PYnn rationale comment). A table loses that locality; if consolidated,
  comments must travel with the table entries. Value is modest — P3.
- **Risk:** low. **Validation:** `test_shim_abi.py` (extern count must not change silently),
  import-time smoke across substrate versions.

### F-08 — Executor scaffolding proliferation in `run.py` — D3, P3, High confidence

- **Locations:** `_execute_streaming` (:6833, 370 lines), `_execute_ingest_stream` (:7205,
  427), `_execute_ingest_locked` (:7719, 400), `_execute_locked` (:8140, 307),
  `_execute_reactor_locked` (:9011, 393), `_execute_streaming_reactor` (:9870, 561),
  `_execute_ingest_reactor_locked` (:10433, 532), `_execute_ingest_stream_reactor`
  (:10967, 527), `_execute_numa_locked` (:12267, 537), `_execute_numa_stream` (:12820, 501),
  plus cleanroom executors (:2126, :3102). Each defines local `_fork_workers` closures
  (:7339, :7347-via-core, :7812, …) even though `_executor_core.fork_workers` (:162),
  `collect_records` (:352), `init_engine` (:448), and `report_poison` (:417) already exist
  as the shared core.
- **Assessment:** the *decisions* are centralized (fork timing, helper-death excuse,
  collect, poison report — see §6.6); what remains duplicated is per-executor wiring:
  state dicts, signal/struct setup, drain dict shapes, loop idioms. The precedent for
  safe consolidation exists in-tree: `_parse_drain_quantum` (`run.py:9540`) "unifies the
  _parse_quantum twins (NUMA locked/stream)".
- **Canonical target:** incremental extractions in the `_parse_drain_quantum` style —
  one twin at a time, each with its architecture/behavior tests — not an executor rewrite.
- **Risk:** medium-high per extraction (supervision loops are where zombie/EOF races
  live; MEMORY.md documents two such bugs). **Validation:** full streaming/reactor/NUMA
  suites + tail-loss harnesses per extraction.

### F-09 — Cleanroom collect/stream re-derives in-process collect logic — D2, P3, Medium confidence

- **Locations:** `_cleanroom_collect` (`run.py:2956`) and `_execute_cleanroom_stream`
  (:3102) vs `_executor_core.collect_records` (:352) / `_drain_records` (:6245).
- **Differences:** the launcher delivers one results memfd from another process (no
  per-worker `out_fds`, no drain child), so the shape genuinely differs; the
  order-by-index sort and record framing logic are nevertheless re-derived.
- **Canonical target:** `collect_records` already accepts a single `results_fd` +
  `order` — `use_drain=True` branch is exactly that shape. Unifying is plausible but
  must preserve `_cleanroom_collect`'s launcher-specific framing handling.
- **Risk:** medium (cleanroom is opt-in; supervision semantics differ — whole-job
  rerun on launcher failure, pinned by `TestCleanroomProcessDeath`).
  **Validation:** cleanroom suites (`FORKRUN_CLEANROOM=0/1` both).

### F-10 — Frozen historical trees that look like duplication — D7, P4, High confidence

- **Locations:** `LEGACY/` (137 files incl. old `forkrun.bash`, `UNIT_TESTS/`),
  `ring_loadables/OLD_MISC/PREV_VERSIONS/v6.27/...` and other per-version blobs.
- **Assessment:** archival artifacts, not live implementations; nothing at runtime
  imports them. Per WO §8 they must not be removed on suspicion. Recorded here only so
  future scans classify them D7 on sight. The embedded base64 blobs in `frun.bash`
  are likewise generated artifacts refreshed by CI/CD, not hand duplication.

## 6.4 Cross-frontend parity matrix

| Behavior | Canonical owner | Bash | Python | Cleanroom | Divergence verdict |
|---|---|---|---|---|---|
| Fork timing (backlog/stall gate) | Engine publish + `run.py:_fork_timing` (Python side) | Scanner requests workers on backlog (`forkrun_ring.c` spawn path) | `_fork_timing` shared by all executors (F-01 is closure plumbing only) | Launcher-internal | Justified: different supervisors, same publish signal |
| Worker spawn/fork | `_executor_core.fork_workers` / engine `spawn_r` | ring subshells | closures over core helper (F-08) | launcher forks | Plumbing differs, decision shared |
| Helper-death excuse | `run.py:_helper_death_disposition` (:8712) | abort-reason query in gate | ~27 consumers, architecture-tested | launcher exit status mapping (`_describe_launcher_failure`) | Python rule single-sourced — exemplar, §6.6 |
| Dispatch kwargs | `base` dict per entry (`run.py:5115,5318`) | n/a (flags) | single-source + `test_dispatch_single_source.py` | envelope check `_cleanroom_eligible` | Justified (language API shape) |
| Input spill (materialized) | `fr_py_copy_range`/`fr_py_spill_sequential`, fallback Python loop in `_spill_to_memfd` | `ring_copy` | layered delegation already | launcher `--src` spill child | Python loop is last-resort rung — keep (F-03 covers the *streaming* variant) |
| DPL transfer ladder | `distributed_pwrite_lazy.c` (CFR→double-splice→direct→pread/pwrite; pipe order flipped `01927cdc`) | delegates to engine | delegates via shim | delegates via launcher | Parity by construction |
| DPL attestation + Q clamp | Engine publishes; rule in `distributed_pwrite_lazy.c:2295` | string validator, magic `4194303` | `_dpl_attestation_ok`, magic `4194303` | C validator, magic `4194303` | **Drift risk — F-05/F-06** |
| Worker invoke ladder | Per-loop invoke bodies; ladder shared in intent | engine worker subshell | `_worker._run` + 5 C loops (F-04) | C loops in launcher | Invoke differs legitimately; ladder duplication is the cost |
| Output collect (map) | `_executor_core.collect_records` | ring_order / direct reads | single site (:352) | `_cleanroom_collect` (F-09) | Mostly parity |
| Ordered delivery | C orderer `ring_order_main` via `fr_py_orderer`; Python `ReassemblyBuffer` fallback (`_reassembly.py:69`) only when orderer unused | ring_order | both paths exist, selected by config | launcher order handling | Justified fallback chain |
| Poison reporting | `_executor_core.report_poison` / `_reactor.report_poisoned` | engine warn | single site | launcher stats fd (`_read_cleanroom_stats`) | Parity |
| Defaults | workers→logical cores both sides (`frun.bash:386`, `_resolve_workers`); Python `order="none"`, `nodes="auto"` kwargs vs Bash `-u`/`-k`, `auto` | flags | kwargs | CLI | Spelling differs, semantics match; no action |
| NUMA blind | engine `g_numa_blind` + attestation mode 2 | `--dpl-numa-blind` | `dpl_numa_blind` → shim setter | `--dpl-blind` | Parity by shared engine gate |

## 6.5 Recommended consolidation plan

Independent follow-up work orders, in priority order. Each is small and separately
reviewable; none should be bundled.

### WO-C1 — Extract `_watch_scanner` helper (F-02)
Objective: one module-level scanner-watch helper; both reactor executors consume it.
Files: `python/forkrun/run.py` only (+ `test_helper_death_excuse.py` census update if the
structural recognizer needs the new shape). Risk: low. Tests: reactor + helper-death suites.
Dependencies: none. **Do first — cheapest win, proves the extraction pattern.**

### WO-C2 — Parameterize `_maybe_fork_workers` (F-01)
Objective: replace 4 closures with one factory over `_fork_timing`.
Files: `run.py`. Risk: low-medium (closure capture). Tests: ingest/streaming suites incl.
slow-producer cases. Depends on: nothing; pairs naturally after WO-C1.

### WO-C3 — Pin or expose the Q-clamp bound (F-05, then F-06 spec/tests)
Objective: stop hard-coding `4194303` in three frontends. Step 1 (no ABI change):
architecture test pinning the constant against the engine header value. Step 2 (optional,
needs ABI justification): expose bound via `fr_py_dpl_launch_ext`.
Files: `run.py`, `frun.bash`, `forkrun_cleanroom.c`, `python/tests/`.
Risk: low (step 1). Tests: `test_dpl_q_sentinel.py`, `test_dpl_frontend_parity.py`.

### WO-C4 — Truthful ingest-drained signal, then C spill routing (F-03)
Objective: land the two-step fix in the documented order — drained signal first,
`ring_copy_main` routing second. Files: `forkrun_ring.c` (protected — requires the
demonstrated-necessity bar), `_shim.c`, `run.py`. Risk: high. Tests: streaming suites +
tail-loss harnesses (600/1000-run). Depends on: rental Tier-2 evidence that the Python
spill actually binds.

### WO-C5 — Worker-loop skeleton in `_shim.c` (F-04) — requires benchmark gate
Objective: answer the `_shim.c:5447` objection explicitly, then extract the
claim/poison/complete ladder behind per-loop invoke callbacks. Files: `_shim.c` only.
Risk: high (hot path). Tests: exactly-once, resilience, plugin/spawn suites + paired
benchmarks. Depends on: nothing, but schedule away from rental freeze.

### WO-C6 — Executor twin extractions (F-08, F-09) — open-ended series
Objective: `_parse_drain_quantum`-style one-twin-at-a-time extractions in `run.py`;
evaluate `_cleanroom_collect`→`collect_records` unification. Risk: medium per step.
Tests: full streaming/reactor/NUMA/cleanroom suites per step.

### WO-C7 — Table-drive `_bindings.py` optional symbols (F-07)
Objective: helper + table, comments preserved per entry. Risk: low. Tests:
`test_shim_abi.py`. Lowest value; do opportunistically.

## 6.6 Explicit non-findings (intentional duplication — do not refactor)

1. **Helper-death excuse rule.** `_helper_death_disposition`/`_helper_death_excused`
   (`run.py:8686,8712`) are the single implementation for ~27 call sites; order
   (consult before abort) is enforced by `test_helper_death_excuse.py`. Exemplar SSoT.
2. **Dispatch bundles.** `map()`/`run()` build one `base` dict per entry point
   (`run.py:5115,5318`); a forgotten field now fails loudly. Pinned by
   `test_dispatch_single_source.py`. The detector surviving `dict(...)` reformatting
   was itself a recorded lesson.
3. **C-flag validation.** `_validate_c_flag` (`run.py:318`) feeds `_validate_c_drain`,
   `_validate_c_worker_loop`, `_validate_c_spawn_loop` — one rule, three invocations.
4. **Collect core.** `_executor_core.collect_records`/`fork_workers`/`init_engine`/
   `report_poison` replaced ten inline copies; remaining executor duplication is
   wiring, not decisions (F-08).
5. **Python worker loop for in-process UDFs** (`_worker._run`). Lambdas/closures cannot
   cross into C worker loops; the C UDF loop serves module/attr payloads in helper
   processes. Different semantics by design (`_shim.c:5447`).
6. **Ordered-delivery fallback chain.** C orderer primary, Python `ReassemblyBuffer`
   when the orderer is not in use; C drain vs legacy drain differ in backpressure
   transport (results pipe as bounded transport). Each rung exists for a measured reason.
7. **Spill ladder** in `_spill_to_memfd` (kernel CFR → C sequential → Python loop):
   each rung runs only on the previous rung's failure; the Python rung is the
   exotic-fd fallback, not a competing implementation.
8. **Attestation validators per language** (F-06) must exist in Bash/C/Python by
   necessity of transport; the finding is about the shared *rule*, not the code shape.
9. **`_shim.c` including `forkrun_ring.c`** is the single-source mechanism for the
   engine, not duplication.
10. **Cleanroom executor shape** (`_execute_cleanroom*`): separate process, separate
    fd layout, whole-job failure semantics — necessarily its own plumbing.
11. **`LEGACY/` and versioned `ring_loadables/` blobs** (F-10): archives, not live code.

## 6.7 Tests and evidence

- **Performed (read-only):** `tools/ssot_scan.py` over `python/forkrun`
  (1906 blocks; 8 groups ≥250 chars, 36 groups ≥120 chars — coordinates cited in F-07);
  AST normalized-hash duplicate pass over `python/forkrun/*.py` functions ≥12 lines
  (2 groups: F-01 pair, F-02 pair); symbol/caller greps for every finding above;
  line-count and executor inventory of `run.py`.
- **Not run:** test suites and benchmarks — this WO is inspection-only and forbids
  behavior-affecting execution of fault-injection suites; findings rest on source
  evidence plus the existing architecture tests cited (`test_helper_death_excuse.py`,
  `test_dispatch_single_source.py`, `test_shim_abi.py`, `test_dpl_frontend_parity.py`,
  `test_dpl_q_sentinel.py`), whose *presence and scope* were verified but whose
  execution was not re-run for this audit.
- **Uncertain without runtime investigation:** whether F-04's C-loop skeleton extraction
  is performance-neutral (needs the benchmark gate in WO-C5); whether F-03's spill
  routing matters on rental hardware (Tier-2 pipe cells decide); exact strictness
  deltas among the three attestation validators beyond the fields cited in F-06.
- **No source, test, build, or configuration files were modified by this audit.**
  The sole repository change is this report.
