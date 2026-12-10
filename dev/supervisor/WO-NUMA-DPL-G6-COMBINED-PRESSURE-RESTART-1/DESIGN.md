# WO-NUMA-DPL-G6 — Gate 0 design note (combined pressure + restart)

Checkpoint verified before any modification: worktree
`/tmp/opencode/worktrees/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`,
branch `WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`,
HEAD=upstream=`1e653eb24352ee5e13754037556fe43a1332f3f2`
("feat(dpl): enable Bash and Python frontend parity"), clean. Ancestors verified:
43cd3faf (G1), 194dd638 (G2), 871262b0 (G3), e9cc4e1f (G3 closure), 1e653eb2 (G4).
`/mnt/ramdisk/forkrun` not touched.

## 1. Exact queue-pressure interlock (reused from G5 bp)

`bp_result.json` (CAPACITY-PREDICATE…-1): scanner interlock in an instrumented
copy of `forkrun_ring.c:core_scanner_loop`, immediately **before**
`__atomic_fetch_add(&t_state->chunk_queue_tail,1)` (current source ~:4744),
conditioned on `steal_target/t_state==0`, env `FR_TEST_QHOLD_ARM=1` +
`FR_TEST_QHOLD_DIR` containing `ARM` and not `RELEASE`. While held it writes
`HELD.<pid>.<tid>` and spins on `RELEASE` (1 ms `fopen` poll, no locks held).
Producer (PID 124751 TID 124778 in bp) reached h=4 t=0 Qn=4=L=4 → DENY →
poll wait → RELEASE → tail advance → evfd_chunk_done token → predicate recheck
PASS → HEAD_PUBLISH. Mechanism is a *hold on tail advancement*, not a fake
predicate: queue fills because the real scanner cannot claim.

## 2. Exact metadata-window hold (reused from G5 f1)

`f1_result.json` (FNUMA1…-1): interlock in instrumented `forkrun_ring.c`
immediately **before** `atomic_store_relaxed(&state[my_node_id].scan_claim_major,
current_major)` (current ~:4854), conditioned on `is_numa && my_node_id==0`
(sole writer of `state[0].scan_claim_major`), env `FR_TEST_FHOLD_ARM/DIR`
(ARM/RELEASE/HELD files, same shape). The scanner has already tail-claimed its
chunk, written the evfd token, waited ready, and snapshotted meta; only the
progress store is held. Scanner-1 therefore keeps stealing node-0 chunks
(tail advances; 943 TAIL_ADVANCE target0 after gate in f1) and indexer-0 keeps
advancing `indexer_major`, while `scan_claim_major[0]` stays 0. Producer on
node1 at major=2048, Qn=1<4 PASS first, then F-NUMA1 evaluated DENY
(oldest=0, half=2048) and blocked 17.3 s; RELEASE → real scanner store →
frontier advance → re-PASS. Release is always via the shared RELEASE file;
no counter is ever written by the test.

## 3. Coexistence in one run

Two independent control dirs (qdir, fdir), both ARMed before launch, each with
its own ARM/RELEASE. The Q gate (pre-tail) is upstream of the F gate
(pre-store) in the same scanner loop iteration, so with both ARMed scanner-0
stops at the Q gate first and never reaches the F gate — the F hold engages
*automatically* only after Q RELEASE, on scanner-0's first post-release claim.
Scanner-1 is unaffected by the F gate (home!=0) and by the Q gate only for
target-0 claims, so after Q release it drains node-0 tails while scanner-0
sits in the F hold. Neither gate touches predicates, eventfds, or counters.

## 4. Producer progression queue-DENY → metadata-DENY

Input 12 MiB, Q=4096 (3072 claims, f1-proven size), nodes=2, workers=4.
Stage A: tails frozen at 0 → node-0 queue head reaches L=4 (`chunk_buffer_limit`
initial 4; DPL path never runs the ordinary adaptive limiter) → ordered
publisher blocks in `fr_dist_wait_capacity` on a queue DENY.
Stage B: Q RELEASE → scanners claim (tail evfd tokens) → queue drains →
publisher resumes publishing node-0/node-1 claims → global major climbs
toward 2048 with `scan_claim_major[0]=0` pinned and node-0 unfinished
(head>min(ready,tail)) → at major>=2048 queue predicate passes (tails are
advancing via thief scanner-1; Qn<L) and F-NUMA1 denies. Same uninterrupted
pipeline; only the Q RELEASE transitions it.

## 5. Short-circuit representation

`fr_dist_capacity_ok` (distributed_pwrite_lazy.c:390) returns 0 at the queue
branch (:397) before the F loop ever runs. The test-only observer (§15)
stashes, from the *actual loaded locals of that call*, which branch decided:
`queue_result=DENY meta_evaluated=0`, or `queue_result=PASS meta_evaluated=1
oldest=… f_result=DENY`. No second evaluation is performed, no DENY is
synthesised, and the test never asserts simultaneous DENY.

## 6. Producer TID identification

Observer records `pid=getpid() tid=syscall(SYS_gettid)` per event (G5 writer,
proven). The blocked thread is an executor pthread inside the ingest process
(bp: PID 124751/TID 124778). Controller reads TID from the
`WAIT_ENTER` record whose preceding `ADMISSION_BLOCK` carries the required
reason, then verifies `/proc/<ingest_pid>/task/<tid>/`.

## 7. Genuine blocking vs pre-wait observation

`WAIT_ENTER` is emitted immediately before the actual `poll(pf,np,-1)` in
`fr_dist_wait_capacity` (:431) — necessary, not sufficient (WO §9). The
controller additionally requires, repeatedly over a >=200 ms monotonic window:
(a) `/proc/<pid>/task/<tid>/syscall` first field == 7 (`__NR_poll`, x86-64;
readable on this host, ptrace_scope=0) — not hardcoded as sole proof: also
(b) task state `S`, (c) no `WAIT_RETURN` record for that seq in the trace,
(d) the same TID/seq throughout. Only then is SIGKILL sent. Crashpoint 8
(wait *entry*, publish side) is explicitly not used as proof.

## 8. Original ingest PID + kill

Bash: production pidfile hook `FORKRUN_TEST_INGEST_PIDFILE` (frun.bash:1705,
parent-written from `$!`); replacement appended at :2643 by the production
handler. Python: same env name written in `_numa_fork_pipeline`
(run.py:11601 fresh, :9584 replacement append). Controller kills exactly that
PID with SIGKILL (never the TID, never a group), after recording
trace + /proc evidence.

## 9. Bash supervision (actual)

Stock canonical selection (G4): `FORKRUN_NUMA_INGEST=distributed-pwrite-lazy`,
no wrapper function → frun.bash:1694 direct builtin launch, attestation
`DPL_LAUNCH_V1`. Death observed via ingest death pipe (`ring_poll` type 5,
`INGEST_DEATH` arm frun.bash:2532): reap → frontier capture hook → attestation
validate → abort-reason==0 check → identity revalidate → attempt consumed →
exactly one `attach-v1` builtin launch (:2638). Test copy of frun.bash differs
from production only in embedded loadable (instrumented .so), handler text
identical — the LB7/LG/LM precedent. No test supervisor anywhere.

## 10. Python supervision (actual)

`_numa_fork_pipeline` forks ingest child → `fr_py_dpl_ingest` (run.py:11587);
reactor watcher `_poll_ingest_once` (run.py:9486, single site for locked +
stream) classifies via `_check_death`, consults `_helper_death_excused`
(abort reason first), `_dpl_try_restart` (:9536) validates attestation +
identity revalidate + abort==0, consumes `dpl_attempted`, forks exactly one
attach replacement via `fr_py_dpl_ingest(...,attach=1)`. Test substrate is
loaded via the existing `$FORKRUN_LIB` override in `_bindings.find_substrate`
— no loader change, production .so untouched.

## 11. Replacement blocked-state observation

Attach seeds next_claim/next_publish=P (published frontier at kill ~=2048),
major=P in `fr_dist_capacity_ok`. With the F hold still active and
`scan_claim_major[0]` still 0, the replacement's first publish evaluation is
queue-PASS/F-DENY (major 2048 >= 0+2048) — provided node-0 is unfinished at
that evaluation (thief keeps advancing tails but head keeps growing as the
replacement publishes node-0 claims; if node-0 momentarily drains, evaluate
record shows a PASS and the *next* publish re-denies with pin=0). Controller
waits for a replacement-PID `WAIT_ENTER` with reason=FNUMA1 + /proc poll
confirmation before releasing F; if the replacement instead publishes past
2048 without ever blocking (recorded honestly), the cell still proves
attach-under-hold + completion, marked down accordingly.

## 12. Metadata release + resume

Controller creates fdir/RELEASE (same mechanism as f1). Scanner-0's held
iteration completes the real relaxed store; subsequent claims advance
`scan_claim_major[0]`; indexer/scanner progress raises `oldest`; evfd tokens
(written by real tail claims) wake the replacement wait; predicate rechecks
purely in production code; EOF sentinel published once by the replacement
generation (attach finisher path not taken: no sentinel at attach).

## 13. EOF / accounting / output validation

Bash: ordered `-k` output diffed byte-for-byte vs input (LM pattern).
Python locked: `order="index"` attempted for true byte-exactness (fallback:
sorted-lines exact + byte counts, documented — G4 used sorted compare under
order=none). Accounting: DPL report JSON (totals acquired/materialized; attach
seeds B) + `ring_dpl_frontier` outfile hook at reap (Bash) / trace P at kill
+ final frontier via report; sentinel exactly one (frontier sentinel=1,
eof_idx==queue_items, G3 clean-exit validation in both handlers must pass —
a duplicate sentinel would fail the handler's own validation and the run).
Output byte count == input byte count asserted in all cells.

## 14. Reused artifacts

bp + f1 instrumented *mechanisms* (gate code adapted to current anchors —
the G5 .so files themselves predate G1–G4 and cannot be reused), G5 writer
format, LB7/LG/LM crash-frun pattern, G4 pidfile hooks, f1 input shape
(12 MiB lines, regenerated), fr_dist crashpoint macro build flag.

## 15. New seam decision

Existing instrumentation cannot establish (a) which predicate branch denied
in the *current* build, (b) TID-at-poll, (c) WAIT_RETURN absence — G5 diag
writes were in out-of-tree copies of an older source. Therefore ONE narrow
addition to `distributed_pwrite_lazy.c`, compiled only under the existing
`FR_DIST_TEST_CRASHPOINTS` macro:
- TLS stash (actual loaded locals/branch outcome) written inside
  `fr_dist_capacity_ok` under `#ifdef`; no logic change (pure copies of
  locals already loaded; the original `return` expressions untouched).
- Trace emits in `fr_dist_wait_capacity` only: `ADMISSION_BLOCK`,
  `WAIT_ENTER` (immediately pre-poll), `WAIT_RETURN`.
- One bounded write per record to `$FR_DIST_TEST_ADMISSION_TRACE`
  (open-append-write-close, G5-proven), format
  `FR_DIST_ADMISSION_TRACE_V1 event=… pid=… tid=… seq=… mono_ns=… …`.
- Env-unset ⇒ single cached TLS check, no emission. Production builds:
  macro absent ⇒ code does not exist.
Crashpoint 22 **not** added: a STOP before poll would destroy the genuine
blocked state it purports to prove; observer + /proc is sufficient (WO §6
preference).
Scanner interlocks live **only in patched copies** built by the committed
builder (ring.c is protected/frozen in-repo; patches anchor-fail loudly on
drift). Builder: `UNIT_TESTS/build_dpl_g6_artifacts.sh` → staged temp tree,
patched ring copy, repo DPL copy (with observer), builds Bash .so +
Python substrate + b64-swapped frun copy. Production blobs/handlers untouched.

## 16. Python executor paths share one fixture

Locked (`_execute_numa_locked`) and streaming (`_execute_numa_stream`) both
route through `_numa_fork_pipeline` (fresh ingest fork) and
`_poll_ingest_once`/`_dpl_try_restart` (supervision) — verified run.py:9486,
9536, 11572–11619, 11959, 12491–12602. One controller drives both; only the
driver entry (`map` vs consuming `stream()`) differs. Streaming is therefore
run, not deferred, unless the spike shows a concrete incompatibility, which
would then be recorded as the §18 qualification with the exact obstacle.

## Controller shape

Committed `UNIT_TESTS/g6_controller.py`: spawns the real frontend (Bash
`timeout … bash -c "source '<g6 frun copy>'; … frun --nodes=@2 -k …"`, or a
generated Python driver subprocess with `FORKRUN_LIB=<g6 lib>` running
map/stream), arms both gates before launch, sequences Q-release →
F-block verify (/proc) → SIGKILL → replacement verify → F-release, always
RELEASEs both gates in `finally` before any termination, kills only exact
recorded PIDs, writes `result.json` (timeline, traces, assertions) and
returns non-zero on any failed gate. Bash comprehensive suite gains section
LN calling this controller (gated on `$FORKRUN_G6_TEST_FRUN`, LB7-style SKIP);
`python/tests/test_dpl_g6_combined_pressure.py` calls the same controller
for locked (+stream), SKIP unless `$FORKRUN_G6_TEST_LIB` is set — never a
silent pass. Optional queue-kill companion = same controller with
`--queue-kill` (kill verified during Stage A, Q released after replacement
launch) if the combined cell passes cleanly.
