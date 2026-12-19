# EOF-protocol spirit audit (2026-12-19)

Audit of every parent-side "done / wait for work / wait for EOF"
determination in `python/forkrun/run.py` + `_reactor.py` against
`DOCS/EOF_PROTOCOL.md` (§1 three conditions in strict order;
§2 write-once-never-read EOF wakeup; §3 co-polling + processing
priority). Engine-side (`forkrun_ring.c`) is the protocol's home
turf and was not re-audited here except where cited.

## Compliant (protocol followed, sometimes explicitly)

| Site | Evidence |
|---|---|
| `_spawn_quiescent` (run.py:9383) | Textbook §1: C1 supplier-done → C2 no-live-worker → C3 spawn-pipe-empty (select 0). Comments cite §1. Four call sites (9906, 9961, 11125, 12923) all gate the spare-drop on it. This was the W-STREAMDRAIN fix — protocol-shaped by construction. |
| Pump done-checks (run.py:12981, 11152, 10039, 6296 `_drain_records`) | All require (supplier done / pump_done) AND no live workers AND signal-pipe EOF (`sig_eof` = read()==b"" after all write ends close) AND buffers empty. C1 before C2 where a supplier exists. |
| `_pipeline_quiescent` (9719) | C1-equivalent for the NUMA pipeline (ingest clean + full index/scan coverage); used in fork gate + pump done. |
| Fork-gate quiescence fallback (12349) | Pipeline-done checked *after* publish-fork each round (C1-aware ordering); empty-input vs anomaly separated by fstat. |
| Engine claim path | Protocol §1-§4 as written; not re-audited. |

## Violations (protocol not followed in spirit)

### V1. Quiescence discovery is poll-cadence, not event-driven — `_reactor.py` loop + `service()` hook (MEASURED, the bimodality bug)

Worker deaths are event-driven (death pipes in select set), but
*helper* deaths (ingest/index/scan) are discovered only when
`service()` runs `_watch_numa_pipeline` once per round — and a
round only advances when select returns. After the last worker
dies, if the last helper exits a few ms later, the loop selects
with nothing readable and pays a full `poll_timeout` (100ms) to
rediscover quiescence. Measured: bimodal 70ms/165ms elapsed on
discard cells, identical ingest work in both modes
(`BIMODALITY_ANALYSIS.md`). Protocol shape: helpers' death pipes
*are* write-once-never-read EOF signals already (POLLHUP at exit;
sole reader = classification). They are just not in the select
set. **Fix: ExtraWatch wake-only enrollment (queued).**

### V2. Legacy fork-gate sleep loops — run.py:7883, 7920, 10573, 10625

Four `while True: ... _time.sleep(0.05)` loops (UMA + NUMA twins)
poll `fr_py_data_ready()` + helper deaths at 50ms cadence. The
NUMA gate loop (12318ff) was already converted to the
ramp+backlog design (W-PYFORKGATE); these four are the older
shape: discovery latency up to 50ms ×(stall iterations), and —
worse — they check conditions in *poll order repeated*, not
C1→C2→C3 structured order. Effect is latency, not correctness
(conditions are conjunctions; order doesn't change the verdict,
only discovery time). Still spirit violations: "wait for supplier"
should be event-driven (data-ready eventfd exists in-engine:
`evfd_indexer_arr` / ingest publish — the Python side polls a
counter instead of selecting on an fd nobody writes... the
engine *does* write `evfd_ingest_data` on ingest progress in the
C copy path but the Python spill never signals it — the known
pre-flight poll gap from MEMORY.md). **Fix direction: select on
a readiness fd (requires shim exposure) or keep ramp; at minimum
converge the four loops onto the W-PYFORKGATE ramp shape.**

### V3. `_drain_records` termination poll — run.py:6248

`select([signal_r], [], [], 0.1)` per iteration: after `sig_eof`,
the loop still spins at 10Hz checking `alive` via waitpid.
Termination requires (no alive ∧ sig_eof ∧ pump_done) — correct
conjunction, poll-discovered. Latency-only (≤100ms tail), same
class as V1. **Fix: death pipes in the select set (legacy path has
pids, not death pipes — it uses waitpid; would need the same
watch enrollment the reactor path gets).**

### V4. Legacy executor reap loop — run.py:8215-8269

`while alive: waitpid WNOHANG ×N; scan check; sleep(0.005)`.
Poll-discovered worker completion at 5ms cadence. Correct
conjunction (workers gone ⇒ scanner necessarily finished, per
engine invariant cited at 8206), latency-only. Spirit: no
upstream-done evfd exists on this path (workers are the suppliers
here; their death pipes exist in the reactor path but this legacy
path predates it). **Fix direction: enroll worker death pipes if
the legacy path is kept long-term; low priority (5ms quanta).**

## Latent risks (compliant today, fragile tomorrow)

- **L1. `check_scanner_death` close-on-classify vs V1 fix
  interaction.** Wiring helper death pipes into the reactor watch
  set must disarm each fd at classification (it closes it) *and*
  rebuild the watch set per round (it does — `reactor_watch_fds`
  rebuilt every round). If a future refactor caches the watch
  list, a closed-and-reused fd number would corrupt selection.
  Guard: build watch fds from live `helpers` state each round
  (the SSoT builder), never snapshot.
- **L2. `_spawn_quiescent` C3 is a zero-timeout select.**
  Correct today (buffered request ⇒ readable). If the spawn pipe
  ever becomes nonblocking-read elsewhere, C3 must stay a *peek*,
  not a consume. Comment already says this; keep it pinned.
- **L3. Pump done-checks evaluate conditions in mixed order**
  (e.g. 12981: `pump_state["done"]` (C1-derived) ∧ no-live ∧
  sig_eof ∧ empty buffer). Conjunction ⇒ verdict-safe, but the
  §1 ordering discipline exists to prevent *acting* on C2 before
  C1 (the spare-drop bug class). The spare-drop itself is
  correctly gated everywhere (§1 table above); the done-checks
  only *stop*, they don't *announce EOF downstream* — safe.
  Worth a comment at each site naming which conjunct is C1, so a
  future reorder doesn't silently break the invariant.

## Not violations (checked)

- Gate ramp (`_GATE_POLL_*`): readiness is level-polled at
  ≤4ms with supervision cadence preserved — a deliberate,
  measured design (backlog floor), not an EOF determination.
  Its 50ms supervise tick is the V1 class but bounded and
  startup-only.
- `_waitpid_until` 2ms poll: bounded join with deadline
  semantics; the deadline, not the poll, is the contract.
- Engine-side scanner/worker EOF: protocol-conformant by
  construction (home turf).

## Summary judgment

The protocol's *correctness* discipline (C1→C2→C3 conjunctions,
never announce EOF early) is followed everywhere it matters —
the W-STREAMDRAIN class is closed. The *liveness* discipline
(event-driven discovery via never-read wakeups) is followed for
workers and the C-drain results pipe, but not for pipeline
helpers or the legacy paths: those pay poll quanta (100ms / 50ms /
5ms) to discover states that already have write-once fd-visible
signals. One measured user-visible effect (bimodality); the rest
are tail-latency only. Fix order: V1 (measured) → V2 (converge
loops) → V3/V4 (legacy tail latency, when those paths are next
touched).

## Addendum: full event-driven conformance inventory (owner's
three mechanisms: eventfd wake / bounded-timeout backstop /
spin-then-poll)

Every sleep/select/poll in `python/forkrun/*.py` (29 sites),
classified. Engine side (`forkrun_ring.c`) already conforms:
bounded polls always co-poll the relevant `evfd_*` (e.g.
`poll(pfds, 2, 100)` sites), claim-gate waits are spin-then-poll
(usleep(100) → poll 2ms with monotonic backoff, SHAPES Shape 4),
ENOSPC sleeps are the documented fallow exception.

| Site | Mechanism today | Verdict |
|---|---|---|
| `_reactor.py:1167` main select (death+spawn+trap fds) | event-driven; 100ms timeout is backstop only | ✓ conformant (the backstop is what V1's fix must not remove) |
| `_reactor.py:1227` `sleep(poll_timeout)` when watch empty | pure sleep, no fd armed | ⚠ violation-adjacent: reachable only when no workers/spawn/trap fds exist; bounded by construction. Dormant quantum with no event to shorten it. Rarely hit; note only. |
| `_reactor.py:1447` poll_once select | event-driven + caller timeout | ✓ |
| `_reactor.py:1284` trap-ack wait select | event-driven on the ack fd itself + timeout | ✓ (the ack is the event; timeout is the Shape-3 escape) |
| `_reactor.py:491` death-confirm sleep 5ms | poll-confirm after pipe EOF seen, deadline-bounded | ~ spin-then-poll's poll half; acceptable (death already known; confirming exit status). 5ms quantum on a rare path. |
| `_reactor.py:630` SIGKILL respawn backoff | deliberate jittered delay | ✓ policy, not discovery |
| `_reactor.py:1030, 1602` zero-timeout peeks | nonblocking checks | ✓ (peeks, not waits) |
| `run.py:6248` `_drain_records` select 100ms | event on signal_r + 100ms backstop | ~ conformant mechanism; V3 is about the *termination* check riding the same cadence |
| `run.py:7883, 7920, 10573, 10625` sleep(0.05) loops | pure poll loops | ❌ V2 (see above) |
| `run.py:8269` legacy reap sleep 5ms | poll loop | ❌ V4 (5ms quanta; legacy path) |
| `run.py:9419, 9965, 11136, 12965` select(...,0) peeks | nonblocking | ✓ |
| `run.py:10524` spill select 20ms | event-driven (ingest death + reactor fds) + 20ms backstop | ✓ conformant — the model V2 should converge to |
| `run.py:12371/12375` gate ramp sleeps | spin-then-poll ramp (0.5→4ms) + 50ms supervise tick | ~ deliberate measured design (Shape 4 cousin); supervise tick is a bounded backstop. Startup-only. |
| `_resume.py:242` waitpid poll 2ms | bounded-join backstop | ✓ (deadline is the contract; SIGKILL path) |
| `_childreg.py:207` reap poll 5ms | teardown-only bounded reap | ✓ (post-mortem path; latency irrelevant) |

**Pattern:** the reactor core is conformant; the shortfalls are
all in *executor glue around* the reactor (legacy loops, drain
termination, helper watches) — i.e., AI-era Python accretion
exactly as the owner suspected. The fix direction in every case
is the same: enroll the already-existing write-once fd (death
pipe / signal pipe / results pipe) in the wait, keep the timeout
as backstop. No new mechanisms needed — `ExtraWatch` + the
existing death pipes cover V1/V3; V2 needs the readiness fd the
engine already writes (`evfd_ingest_data` on the C-copy path) or
convergence onto the 10524 select shape; V4 needs death pipes on
the legacy path or acceptance as documented legacy latency.
