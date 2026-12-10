# WO-NUMA-DPL-G7 — Design note (Gate 0 audit + sub-gate plans)

Starting state verified: worktree/branch as WO, HEAD=upstream=remote=
`f274b49fdec0595051cbd839dfed095160974f64` (G6), clean; G1–G6 ancestors
104 verified (43cd3faf, 194dd638, 871262b0, e9cc4e1f, 1e653eb2, f274b49f✓).
`/mnt/ramdisk/forkrun` untouched.

Host (verified at Gate 0): i9-7940X 14c/28t, 128 GiB, kernel
`7.1.10-200.numa_emu.fc44.x86_64`, cmdline contains `numa=fake=4`,
4 fake nodes each listing all 28 CPUs, node distances all 10, ~32 GiB
per fake node (numactl). This is the G7D environment as-is.

## G7A — Q1 hang closure

Original evidence (from G6 RESULTS §22 + controller code): one in-suite
Python queue-companion run hung after both RELEASEs; driver+replacement+
scanners idle; orphans later SIGKILLed by exact PID by hand. Pre-hardening
release order was queue+fnuma back-to-back; current (post-G6-hardening)
order is queue → replacement-progress → fnuma1, plus exact-descendant
cleanup. Plan:
1. Add failure-time diagnostics to `g6_controller.py`: on timeout/stall,
   BEFORE any kill, snapshot to `failure-diagnostics.json` in the workdir:
   controller phase/checks so far, descendant tree (pid/ppid/state/wchan/
   cmdline), per-thread syscall+stat+wchan for driver & all descendants,
   fd readlinks for driver+ingest pids, trace tail + event counts +
   last ENTER-without-RETURN, qdir/fdir listings+mtimes, pidfile contents,
   ingest/replacement liveness. Bounded cleanup afterwards (exact PIDs).
2. `--wait-timeout` controller arg (default 180; soak uses 60).
3. Soak: `UNIT_TESTS/g7a_soak.py` runs the Python queue companion 100×
   (fresh workdir under manifest `g7a-soak/run-NNN`), shell-timeout bound
   per run, stops at first failure preserving diagnostics, checks no
   leaked `driver.py`/controller descendants remain after each run.
4. Disposition per WO §1.4. If hang recurs with diagnostics: classify
   (controller vs supervisor vs DPL vs downstream) from snapshot before
   any fix; smallest justified correction; restart soak from zero.

## G7B — metadata-ring wrap-around (source audit)

- `META_RING_SIZE=4096`, `META_RING_MASK=4095` (forkrun_ring.c:1578).
  `meta_ring[4096]` in GlobalState (:1767); per-node `chunk_queue[4096]`
  (:1796) — same size, different recycling semantics: queue slots are
  indexed by per-node cumulative `chunk_queue_head/tail` (u64, never
  wrap in supported lifetimes) masked at access; meta slots indexed by
  global monotonic `major` masked. Slot reuse safety = F-NUMA1 window:
  publish frontier < oldest+2048 over unfinished nodes
  (`indexer_major`/`scan_claim_major` pins, INVARIANTS §17).
- DPL: `major == claim i` (absolute, attach-seeded at P); meta written
  before head release; `ingest_publish_idx = major+1`; EOF sentinel is a
  meta entry at major=total_claims. Attach derives P from head sum
  (G1 reconcile is wrap-safe by construction: heads are cumulative u64;
  terminal major = H−1 compared against slot at `(H−1)&MASK`).
- Test: 12000 claims (49,152,000 B at Q=4096) ≥2 full traversals
  (8192) + margin; slow consumer = F-hold episode (scanner-0 store held,
  window backpressure at 2048) + slow payload (Python sleep-per-batch;
  Bash `-j` minimum + payload probe, else hold is the slowed consumer)
  + observer HEAD_PUBLISH slot-index evidence `(major&4095)` reuse at
  m, m+4096, m+8192 with downstream correctness (byte-exact + union of
  majors + EOF=1). Recovery-after-wrap: kill at verified frontier
  (trace HEAD_PUBLISH major ≥ 5000 observed, not assumed), one attach,
  continue across second wrap. Frontends: Bash stock, Python locked,
  Python stream — all on production-pattern paths with g6 test build
  (observer/interlocks) since slot-reuse evidence needs the trace;
  plus a production-artifact fresh run at 12000 claims per frontend
  (no observer) for byte-exactness on shipped code.

## G7C — artifact integrity (inventory facts)

- Runtime Bash path uses **embedded** b64 in frun.bash only;
  `ring_loadables/forkrun-libs/*.so` are CI distribution inputs:
  release workflow `build` job (per-arch Docker, `-O3 -flto=auto …`,
  date/time pinned, colocated freshness rebuild+cmp) → `embed` job
  moves them into forkrun-libs/, runs `update_frun_base64`, then
  decode-and-cmp verify gate, auto-PR commits libs+frun.bash together
  (e.g. 74ef0c9f). Sanitizer workflow builds from libs files.
  Python substrate is separate (`Makefile.substrate`, `FORKRUN_LIB`/
  co-located search; MANIFEST.in excludes .so from sdist).
- Divergence: DPL dev commits updated embedded payloads (x86 keys +
  native only) without updating libs/*.so; libs = last CI auto-build
  (pre-DPL source). Keys aarch64/ppc64le/s390x/riscv64 are absent from
  embedded map on this branch — aarch64 runtime would miss its blob.
- Encoder issue: `update_frun_base64.bash` extracts
  `_forkrun_file_to_base64` stopping at the first line *starting* with
  `}` — truncated encoder produced header `0 42` (G6 measurement);
  the verify gate in the same workflow extracts with exact-`}` method.
  G7C will reproduce in isolation, fix the extractor in
  `ring_loadables/update_frun_base64.bash` (not protected), and prove
  round-trip + decode-cmp for every key.
- Sync plan: rebuild x86-64-v2/v3/v4 locally with CI flags
  (`-O3 -flto=auto -fno-strict-aliasing -fno-semantic-interposition
  -fomit-frame-pointer -fno-math-errno -ftree-loop-im
  -ftree-loop-ivcanon -fPIC -Wl,-O1 -Wl,--as-needed -Wl,-Bsymbolic
  -ldl -DNDEBUG -march=… -mtls-dialect=gnu`, DEFS incl. GIT_HASH=
  short HEAD, date/time pins), strip, freshness-rebuild cmp; update
  libs x86 files; regenerate embedded payloads for the *existing* key
  set via fixed updater (staging dir with the x86 libs); verify each
  key decode==libs file; hook-free strings checks; smoke on production
  artifacts (Bash fresh+restart, Python fresh+restart, ordinary path).
  Other arches: no cross toolchain assumed — document that full
  multi-arch sync is the CI embed job's job on merge/tag, now unblocked
  by the extractor fix; do not embed stale other-arch libs.

## G7D — fake-NUMA qualification

Environment as above. Semantics: fake nodes partition memory
(~32 GiB each, MPOL_BIND allocates from the named fake node) but share
all CPUs (affinity intersections are all-28; executor CPU placement is
not node-local in any physical sense) and distances are uniform 10
(no remote penalty modelled). Per-node executor *logical* ownership,
claim target_node, and policy-call evidence remain testable; physical
page-placement claims do not follow. Matrix: Bash stock / Python locked
/ Python stream × {empty, small, exact-Q, Q+1, partial, large} +
combined pressure (G6 cells under @4) + queue/F companions + recovery
(G4-style kill) + wrap (G7B) + abort-in-flight (G4 test) + stream-death
abort-only. Node selections: @2, @4, noncontiguous dpl_nodes (e.g.
"0,2" / "1,3" subsets where API allows). No tuning changes; any
perf numbers labelled fake-NUMA characterization only, and in fact no
perf claims will be made.

## Order & checkpoints

G7A diagnostics commit → soak (background during G7B/G7C read-only
audit) → G7A disposition commit if code changed → G7B test+controller
commit → G7C sync commit → G7D test commit (if new) → full regression
(nightly-scale: standalone, comprehensive full, test_frun, full Python
suite) → FINAL_REPORT. Each sub-gate pushed before moving on.
