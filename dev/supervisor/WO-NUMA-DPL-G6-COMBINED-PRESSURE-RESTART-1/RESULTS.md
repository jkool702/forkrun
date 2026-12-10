# WO-NUMA-DPL-G6 — Combined pressure restart: results

```text
Overall: [G6 COMPLETE WITH QUALIFICATIONS]
```

**Headline:** one uninterrupted production DPL run per frontend proves the
sequential transition queue DENY (metadata skipped) → scanner release →
queue PASS / F-NUMA1 DENY at major 2048 → producer verified blocked inside
the real `poll()` → SIGKILL of the exact original ingest → exactly one
production-supervised `attach-v1` replacement (which re-blocks on the same
window) → metadata hold released → resume → single EOF sentinel →
byte-exact output. Bash stock, Python locked/map, and Python streaming
all pass; queue-only companions (Bash + Python) pass. One intermittent
hang was observed once in the Python queue-only companion in-suite
(1 of ~11 runs; see §22 qualification Q1) and not reproduced in 15+
subsequent runs after hardening the companion release sequencing.

## 1. Starting repository identity

Worktree `…/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`,
branch same, HEAD=upstream=`1e653eb24352ee5e13754037556fe43a1332f3f2`
"feat(dpl): enable Bash and Python frontend parity", clean at start.
Ancestors verified: 43cd3faf (G1), 194dd638 (G2), 871262b0 (G3),
e9cc4e1f (G3 closure), 1e653eb2 (G4). `/mnt/ramdisk/forkrun` untouched.
Production embedded blobs: `frun.bash` sha256
`3809eae5…` == HEAD at start and end (unchanged). Note pre-existing:
`ring_loadables/forkrun-libs/*.so` decode-compare differs from the
embedded payloads (libs artifacts predate the DPL b64 updates) — observed
at Gate 0, not modified, out of G6 scope; embedded payloads themselves
carry `DPL_LAUNCH_V1`/`attach-v1` and zero crashpoint strings.

## 2. G5 pressure-mechanism reuse

Reconstructed from `bp_result.json` / `f1_result.json` + experiment
scripts (full mechanism in DESIGN.md §1–2): bp = scanner interlock before
the tail fetch-add on node 0 (`FR_TEST_QHOLD_ARM/DIR`, ARM/RELEASE/HELD);
f1 = scanner-home-0 interlock before the `scan_claim_major` store
(`FR_TEST_FHOLD_*`), queue tails advancing via thief scanner-1 while the
store is held. The G5 `.so` files predate G1–G4 (no frontier/attestation/
type-5 death pipe) and were **not** reused as artifacts; the mechanisms
were re-applied to current sources in staged copies by the builder
(anchor-checked). G5 report read in full; its §18 recommended exactly
this WO (with the §8 short-circuit correction this WO adds).

## 3. G6 design and test-seam decision

DESIGN.md (this directory). Seam decision: existing instrumentation
could not show which predicate branch denied in the current build, nor
TID-at-poll, nor WAIT_RETURN absence. Added ONE test-only observer to
`distributed_pwrite_lazy.c` under the existing `FR_DIST_TEST_CRASHPOINTS`
macro (stash of actual loaded locals + emits in `fr_dist_wait_capacity`
and at head/EOF publish). **Crashpoint 22 not added**: a STOP before
`poll()` would destroy the blocked state; observer + `/proc` syscall
verification is sufficient (WO §6 preference). Scanner interlocks live
only in builder-patched staged copies (`forkrun_ring.c` is protected in
the repo and untouched). SSoT: the admission decision remains solely
`fr_dist_capacity_ok`; the observer copies its already-loaded locals and
never re-evaluates or feeds back (see §24).

## 4. Test-only build configuration

`UNIT_TESTS/build_dpl_g6_artifacts.sh <outdir>` builds from current
sources into a staging tree: `forkrun_ring_g6.so`,
`libforkrun_python_g6.so`, `frun_g6.bash` (production handler text,
payload regenerated with the repo encoder; the shipped
`update_frun_base64.bash` extractor truncates the encoder at an inner
`}` and produced corrupt `0 42` headers — measured, worked around and
documented in the builder), all with `-DFR_DIST_TEST_CRASHPOINTS
-DFR_DIST_TEST_QUEUE_HOLD -DFR_DIST_TEST_FHOLD`. Builder asserts:
observer/interlock strings present in test builds, absent from
production substrate and decoded production embedded v4 blob, copy's
x86_64_v4 payload decodes byte-identical to the g6 `.so`. Artifacts used
for the evidence below: `/tmp/opencode/g6-build1/` —
`forkrun_ring_g6.so ca728813…`, `libforkrun_python_g6.so 40fa8faf…`,
`frun_g6.bash dfc838f7…` (full hashes in `/tmp/opencode/g6-build1.log`).
Controller: `UNIT_TESTS/g6_controller.py`
(Bash `LN` section in `test_frun_comprehensive.sh`; Python
`test_dpl_g6_combined_pressure.py`).

## 5. Bash stock pressure transition

Stock canonical selection (`FORKRUN_NUMA_INGEST=distributed-pwrite-lazy`,
no wrapper; frun.bash:1694 direct builtin), nodes=2, Q=4096, 12 MiB /
3072 claims. Queue block (verified): `event=ADMISSION_BLOCK
pid=3137867 tid=3137871 seq=5 target=0 major=9 queue_result=DENY
meta_evaluated=0 f_result=SKIPPED reason=QUEUE_CAPACITY h=4 t=0 Qn=4 L=4`.
After Q RELEASE and real tail progress: metadata block
`pid=3137867 tid=3137872 seq=988 major=2048 queue_result=PASS
meta_evaluated=1 f_result=DENY reason=FNUMA1 h=1006 t=1005 Qn=1 L=4
pinned=1 oldest=0 half=2048`. Cell **PASS** (g6-bash3; also g6-bash2
identical sequence, and LN inside comprehensive §L).

## 6. Python locked/map pressure transition

`forkrun.map(..., nodes="@2", workers=4, dpl=True, dpl_q="4096",
order="index")`, production `_numa_fork_pipeline` + `_poll_ingest_once`.
Queue: `pid=3138053 tid=3138056 seq=7 major=10 … Qn=4 L=4 DENY/SKIPPED`.
Metadata: `tid=3138058 seq=1013 major=2048 … PASS, Qn=1<4, oldest=0 DENY`.
Cell **PASS** (g6-pylocked2; repeated in-suite multiple times).

## 7. Python streaming result

`forkrun.stream(..., dpl=True, order="index")` through
`_execute_numa_stream` (shared `_numa_fork_pipeline`/`_poll_ingest_once`
— one fixture drives both executors, DESIGN §16). Queue seq=9 Qn=4 DENY;
metadata `tid=3138094 seq=1105 major=2048 PASS Qn=0<4 oldest=0 DENY`;
replacement re-block verified; byte-exact. Cell **PASS** (g6-pystream1).
Streaming coverage is therefore proven, not qualified.

## 8. Queue-denial trace

All cells: h=4, t=0, Qn=4=L, `queue_result=DENY meta_evaluated=0
f_result=SKIPPED reason=QUEUE_CAPACITY`, followed by `WAIT_ENTER` on the
same pid/tid/seq. Several early ENTERs return immediately on preseeded
`evfd_chunk_done` tokens (hint semantics); the controller re-takes the
latest ENTER until a wait persists (see §10) — recorded counts in
`wait_return_total` (3418 in bash2 full run).

## 9. Metadata-denial trace

All cells: major=2048, `queue_result=PASS meta_evaluated=1 f_result=DENY
pinned=1 oldest=0 half=2048`, Qn∈{0,1} < L=4, target alternates 0/1 by
executor. Oldest=0 is `scan_claim_major[0]` held at 0 by the f1 gate
while node-0 is unfinished (h>min(ready,tail)); 2048 = 0+2048 exactly
the `FR_DIST_META_HALF` boundary.

## 10. Genuine wait proof

Per verified block (queue, metadata, replacement; every cell): observer
`WAIT_ENTER` immediately before `poll(pf,np,-1)`, then ≥3 samples over
≥206 ms of `/proc/<pid>/task/<tid>/syscall` first field `7` (`__NR_poll`)
with task state `S`, and no `WAIT_RETURN` for that seq. Example samples
(bash3 queue): six samples all `7/S`, span 210,761,503 ns. Kill mono_ns
recorded after verification (bash3: block ENTER 147974492971719-equivalent
seq 988, kill 147974797380236 — wait had not returned). A pre-poll trace
alone was never accepted.

## 11. Original ingest-death evidence

SIGKILL to exact pidfile PID only (never TID/group): bash 3137867,
locked 3138053, stream 3138091. Parent observed via production
mechanism (Bash type-5 `INGEST_DEATH` poll; Python death pipe in
`_poll_ingest_once`/`check_scanner_death`), reaped the exact PID
(frontier hook capture `capture=handler` post-reap in Bash).

## 12. Actual production parent classification

Bash handler (frun.bash:2532): reap → frontier capture → attestation
validate (`DPL_LAUNCH_V1 valid=1 infd/outfd/global/q/mask` match) →
`ring_abort_reason==0` → identity revalidate == captured → attempt
consumed → one `attach-v1` launch. Frontier at reap (bash3-class run):
`heads=0:879,1:1169 queue_items=2048 publish_idx=2048 eof_idx=none
sentinel=0 data_frontier=2048 lag=0` — the exact expected frontier at
major 2048. Python `_dpl_try_restart`: attestation + nodes/Q match +
identity revalidate + abort==0, `dpl_attempted=1` before fork.

## 13. G3 restart-attempt evidence

Pidfiles contain exactly 2 lines in every cell (original + one
replacement; `attach_pid=` record in Bash frontier hook). No third
generation in any run (final pidfile asserted ==2 after exit).

## 14. G2 attach evidence

Replacement HEAD_PUBLISH sets are disjoint from gen1 and union-complete:
bash3 gen1 majors 0..2047 (2048), gen2 2048..3071 (1024); locked/stream
identical split. Attach used attested nodes/Q (report `Q=4096,
num_nodes=2`, mask 0,1), seeded frontier P=2048/B=2048·4096, skipped
preseed, no sentinel at attach (`sentinel=0` above).

## 15. Replacement blocked-state evidence

Every combined cell: replacement's first publish evaluation re-denies on
the same window and is /proc-verified in poll before F release —
e.g. bash3 `pid=3137889 tid=3137891 seq=1 major=2048 queue PASS Qn=1<4
oldest=0 f DENY`; locked/stream analogous. The restart does not bypass
the blocking resource.

## 16. Metadata-hold release and wake proof

F RELEASE created only after replacement-block verification. Scanner-0's
held store then completes through the original relaxed store;
`ADMISSION_PASS` for the replacement pid after release mono_ns observed
(`replacement_resumed_after_release=true` all combined cells);
WAIT_RETURNs before release (stale/preseed/thief tokens) are recorded
in `wait_return_total` and caused only predicate rechecks — no lost
wakeup (resume after authoritative progress in every cell).

## 17. Downstream PID continuity

Bash: indexer pidfile pids (2) alive at replacement launch
(`indexer_alive_at_replacement=[True,True]`, bash2 record); only
INGEST_P is replaced by the handler (single reap/launch site). Python:
exact two pidfile lines; downstream processes are the same forked
pipeline (no respawn API exists for them in either parent). Scanner/
worker PIDs have no pidfile hook in either frontend — recorded as
observed-by-construction (handler replaces only the ingest slot), not
individually enumerated.

## 18. Shared-state continuity

Bash frontier at reap (§12) equals pre-kill published frontier from
trace (2048). Replacement never resets heads/tails (HEAD_PUBLISH q_idx
continues per-node heads; union-complete majors). Eventfds never
reseeded (attach skip is production code path §1194 DPL; tokens flow
only from real tail writes). No queue/meta counter was written by the
controller at any point.

## 19. EOF/sentinel validation

`EOF_PUBLISH` count == 1 in every cell, pid == replacement, e.g. bash:
`major=3072 eof_idx=3073 total_claims=3072`. Gen1 published none.
Frontier sentinel validation in both production handlers passed
(clean-exit EOF check), exit 0.

## 20. Cumulative accounting

HEAD_PUBLISH total == 3072 == 12MiB/4096 in every cell, union-complete
0..3071, gen1+gen2 disjoint. Bash DPL report (gen2, cumulative):
`total_claims=3072 total_acquired=12582912 total_materialized=12582912
failures=0` (per-executor gen2 claims 512+512). Python: totals from
trace + byte counts (report path is Bash-only by `get_string_value`
semantics; stated, not fabricated).

## 21. Byte-exact output comparison

Input 12,582,912 B in all cells; output 12,582,912 B byte-identical:
Bash ordered diff vs input; Python locked `order="index"` vs
`data.upper()`; stream `order="index"` exact (sorted-lines also exact).
`output_byte_exact=true` asserted in-controller before PASS.

## 22. Regression counts and failure analysis

- Standalone: core PASS, ledger PASS (20+invariants), fake-publisher PASS.
- Comprehensive §L (with `FORKRUN_G2_CRASH_FRUN`=g6 copy): **69/69 pass**
  incl. LB7/LC/LG/LH/LM crash matrices on the g6 loadable and LN (2 cells).
  Without crash env: 64 pass / 0 fail / 5 skip (baseline gating), LN pass.
- `test_frun.sh`: **100/100**.
- Python focused (production substrate rebuilt): parity 8, death-contract 9,
  shim-ABI 5, abort-reason 7, helper-death-excuse 17, numa-recovery 8,
  reactor 31, scanner-death 7, ingest-source-setup 4 — all OK.
  G6 python file (g6 lib): 4 tests OK (locked, stream, queue-companion,
  production-separation), repeated 7× full-file OK.
- Full Python suite (1713) **not rerun** in G6 (production Python files
  untouched; focused DPL/supervision suites above cover the touched
  decision). Carried G4/G5 baseline qualifications stand: release-check
  dirty-gate, teardown-disposition flake, T10b timing flake.

**Q1 (qualification):** during one in-suite run the Python queue-only
companion hung after combined releases (controller 180 s timeout;
driver + replacement + scanners left idle, killed by exact PID in
cleanup; orphans from that run were SIGKILLed by exact PID afterwards).
Not reproduced in 15+ subsequent runs (6 standalone loop + 7 full-file
+ sequenced-release hardening runs). Mechanism undiagnosed — candidates
include a fixture release-timing race under load; the companion now
sequences queue-release → replacement-progress → F-release and the
controller kills exact descendant PIDs on failure. Main combined cells
never hung in ~25 runs. If it recurs it should be treated as a defect
report against the attach-under-queue-pressure path, not a flake to
dismiss silently — hence WITH QUALIFICATIONS rather than COMPLETE.

## 23. Production/test artifact separation

Builder strings checks (§4) + production substrate rebuilt via
`make -f Makefile.substrate python-substrate`: 0 observer strings.
`frun.bash` sha256 unchanged vs HEAD; `git diff` shows no production
blob/handler files. Env vars alone never enable hooks in production
builds (macro-absent code does not exist; interlocks exist only in the
staged copy).

## 24. Complete diff and scope compliance

Modified: `distributed_pwrite_lazy.c` (test-only observer under
`FR_DIST_TEST_CRASHPOINTS` only; +143/−2), 
`UNIT_TESTS/test_frun_comprehensive.sh` (+LN section). Added:
`UNIT_TESTS/build_dpl_g6_artifacts.sh`, `UNIT_TESTS/g6_controller.py`,
`python/tests/test_dpl_g6_combined_pressure.py`. Protected files
(`forkrun_ring.c/.h`, `forkrun_substrate.h`, `substratestubs.c`,
`stage0/dist_ingest/*`) untouched; no production behavior change;
no crashpoint 22; no new eventfd/state; predicates/order untouched
(the one structural edit wraps the F-denial return in braces with the
original expression verbatim). SSoT: decision sites affected —
admission classification (observer only, decision still solely
`fr_dist_capacity_ok`/`fr_dist_wait_capacity`); supervision decisions
unchanged (Bash INGEST_DEATH arm / Python `_poll_ingest_once` remain
the single implementations, reused not copied); interlock gates are
test-fixture mechanisms from G5, applied only in staged copies.
Divergence resolved: none (no copies drifted in production code).

## 25. Remaining G5 qualifications

Carried unchanged: queue/meta wrap-around under production DPL
(synthetic only), Python cleanroom DPL unsupported (documented
exclusion), full-suite baseline failures above. New: Q1 hang (§22).

## 26. Next recommended work order

1. Micro-WO: reproduce/close Q1 (queue-kill attach hang) with preserved
   trace + live stack capture on recurrence — or accept as flake with
   the hardened controller after a 100-run soak.
2. Production wrap-around cell (>4096 majors, slow consumer) — the
   remaining G5 evidence gap, independent of G6.

## 27. Commit, push, and remote verification

Commit `f274b49fdec0595051cbd839dfed095160974f64`
"test(dpl): verify restart across combined admission pressure" on
`WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`, pushed;
HEAD==upstream==remote (`f274b49f…`) verified via `ls-remote`, worktree
clean. Test-only artifacts (`/tmp/opencode/g6-build1`) are not
committed; the builder reproduces them from committed sources.

---

## Timelines (controller-recorded mono_ns; same clock as trace)

### Bash stock (g6-bash3)

| Event | mono_ns | PID/TID | Evidence |
|---|---|---:|---|
| Parent launched | 147973858900778 | child 3137824 | controller Popen |
| Original ingest launched | 147974073024815 | 3137867 | pidfile line 1 |
| Queue predicate DENY (Qn=4=L, meta skipped) | 147974072909344 | 3137867/3137871 seq5 | ADMISSION_BLOCK |
| Actual blocked wait confirmed | 147974285945130 | 3137867/3137871 | /proc nr=7 ×6, span 210ms |
| Queue interlock released | 147974286092195 | — | qdir/RELEASE |
| F-NUMA1 DENY (Qn=1<4, oldest=0) | 147974492971719 | 3137867/3137872 seq988 | ADMISSION_BLOCK |
| Producer blocked on metadata wait | 147974797354667 | verified | /proc nr=7, span 236ms |
| Original ingest SIGKILLed | 147974797380236 | 3137867 | kill_mono_ns |
| Replacement PID launched | 147974807637319 | 3137889 | pidfile line 2 (only) |
| Replacement wait observed | 147975149239630 | 3137889/3137891 seq1 | F DENY major2048, /proc nr=7 |
| Metadata hold released | 147975149327334 | — | fdir/RELEASE |
| Replacement resumed | after release | 3137889 | ADMISSION_PASS post-release |
| EOF committed | trace EOF_PUBLISH | 3137889 | count=1 major=3072 |
| Downstream drain / exit | 147975240972186 | rc=0 | byte-exact 12582912 B |

### Python locked/map (g6-pylocked2)

| Event | mono_ns | PID/TID | Evidence |
|---|---|---:|---|
| Parent launched | 147992093546718 | driver 3138046 | controller Popen |
| Original ingest launched | 147992149940109 | 3138053 | pidfile line 1 |
| Queue DENY Qn=4=L meta skipped | 147992152854720 | 3138053/3138056 seq7 | ADMISSION_BLOCK |
| Blocked wait confirmed | 147992394771898 | verified | /proc nr=7 ×6 span 211ms |
| Queue released | 147992394907812 | — | qdir/RELEASE |
| F-NUMA1 DENY Qn=1<4 oldest=0 | 147992533782281 | 3138053/3138058 seq1013 | ADMISSION_BLOCK |
| Metadata wait verified | 147992932776100 | verified | /proc nr=7 span 208ms |
| SIGKILL | 147992932803655 | 3138053 | kill_mono_ns |
| Replacement launched | 147992959015678 | 3138060 | pidfile line 2 (only) |
| Replacement wait | 147993279334142 | 3138060/3138062 seq1 | F DENY major2048 verified |
| F hold released | 147993279422953 | — | fdir/RELEASE |
| Resumed → EOF → exit | 147993495644366 | rc=0 | EOF count=1, byte-exact |

### Python streaming (g6-pystream1)

| Event | mono_ns | PID/TID | Evidence |
|---|---|---:|---|
| Parent launched | 147996733301769 | driver 3138084 | controller Popen |
| Original ingest launched | 147996789667457 | 3138091 | pidfile line 1 |
| Queue DENY Qn=4=L | 147996795492341 | 3138091/3138095 seq9 | ADMISSION_BLOCK |
| Blocked wait confirmed | 147997014541330 | verified | /proc nr=7 span 213ms |
| Queue released | 147997014641646 | — | qdir/RELEASE |
| F-NUMA1 DENY Qn=0<4 oldest=0 | 147997800304522 | 3138091/3138094 seq1105 | ADMISSION_BLOCK |
| Metadata wait verified | 147998093261659 | verified | /proc nr=7 span 213ms |
| SIGKILL | 147998093290561 | 3138091 | kill_mono_ns |
| Replacement launched | 147998103799044 | 3138108 | pidfile line 2 (only) |
| Replacement wait | 147998416234246 | 3138108/3138110 seq1 | F DENY major2048 verified |
| F hold released | 147998416322109 | — | fdir/RELEASE |
| Resumed → EOF → exit | 147998578387372 | rc=0 | EOF count=1, byte-exact |

Queue-only companions (bashq1/pylockedq1 + hardened reruns): kill during
verified queue block (Qn=4=L, /proc nr=7 span ≥206 ms), one replacement,
sequenced releases, byte-exact, EOF=1 — PASS.

## Trace interpretation

- **Why not simultaneous DENY:** `fr_dist_capacity_ok` returns 0 at the
  queue branch (`Qn>=L`) before the F-NUMA1 loop runs — by construction
  (DPL :397 vs :414). The observer records `meta_evaluated=0` exactly on
  that branch; claiming both DENYs in one call would require changing
  production predicate order, which this WO forbids.
- **Queue phase:** scanner tails frozen by the bp interlock → node-0 head
  reaches L → real predicate denies. **Metadata phase:** after Q release,
  thief scanner-1 advances tails (Qn<L, queue PASS) while scanner-0's
  held store pins `scan_claim_major[0]=0` → at major 2048 the *evaluated*
  F branch denies. The hold spans both phases (armed before launch,
  released only after replacement block).
- **Genuine block:** ENTER trace + repeated `/proc/<tid>/syscall==7`
  (poll) + state S + no RETURN — three independent witnesses; kill only
  after all three.
- **Same pipeline attach:** pidfile/frontier/head-publish continuity
  (§14/§18); downstream PIDs unchanged where observable; no reset API
  exists in the attach path and none was invoked.
- **Wake = progress:** post-release `ADMISSION_PASS` follows the real
  scanner store advancing `scan_claim_major[0]`; pre-release token wakes
  re-blocked on recheck (recorded, harmless hint semantics).
- **Single EOF:** gen1 died pre-sentinel in all combined cells
  (frontier sentinel=0 at reap); replacement published the only
  sentinel (EOF_PUBLISH count=1, finisher path not taken).
