# G7D — Fake-NUMA integration qualification

**Disposition: [G7D PASS — FAKE NUMA]**

## Environment (verified at Gate 0 and matrix time)

- i9-7940X, 14c/28t, 128 GiB, kernel `7.1.10-200.numa_emu.fc44.x86_64`,
  cmdline `numa=fake=4`; 4 fake nodes, online `0-3`, each
  `cpulist 0-27`, distances uniform 10 (numactl), ~32 GiB per fake node.
- No BIOS/kernel/tuning changes made. No cache clearing. Load at
  matrix time: idle (loadavg <1 before run).

## Fake-NUMA semantics (what it does/does not emulate)

- **Memory:** fake nodes partition RAM (~32 GiB each); `MPOL_BIND` to a
  fake node allocates from that partition — a real allocation-domain
  effect, observable as distinct node ids in `numa_maps`.
- **CPUs:** every fake node lists all 28 CPUs — affinity to any node is
  the full set; executor "node-local CPU" placement carries no physical
  meaning here. Reports show `affinity_ok` trivially.
- **Latency:** distances uniform 10 — no remote-access penalty is
  modelled. Nothing here measures physical remote-memory cost, and no
  Q/configuration conclusion is drawn from fake-NUMA timing.

## Matrix (production artifacts unless labelled test-build)

Runner `UNIT_TESTS/g7d_matrix.py`, result `g7d-matrix3/result.json`:
**23/23 PASS**, byte-exact everywhere applicable, rc=0.

- Bash stock @4: empty / one / exact-Q / Q+1 / partial / large(49MB),
  noncontiguous `dpl_nodes=1,3`, restart@4 (pidfile STOP+SIGKILL,
  exactly one replacement, frontier-verified).
- Python locked @4: same fresh set + noncontiguous + restart (200MB
  input, kill at 100 ms post-fork — attestation landed, mid-run).
- Python streaming @4: empty/small/large + DPL restart (200MB).
- Ordinary (non-DPL) stream ingest kill: driver aborts rc=1, no
  replacement (abort-only semantics preserved; DPL regular-file
  streams restart via `_poll_ingest_once`, proven above).
- Combined queue/F pressure @4 (test build, G6 controller `--nodes 4`):
  PASS — queue DENY seq14 Qn=4 → F DENY target2 major2048 Qn=0 → kill →
  replacement re-block verified → byte-exact, EOF=1.
- Wrap @4: `large` cases are 12000 majors on production artifacts
  (byte-exact); recovery-after-wrap is G7B on this same boot.
- Ownership (test-build trace): `dpl_nodes=1,3` on @4 → HEAD_PUBLISH
  targets ⊆ {1,3} for both Bash and Python (executor node == claim
  target_node by construction; no `i % num_nodes` routing).
- Abort-in-flight: G4 parity suite (`test_abort_in_flight_no_restart`)
  passes on this boot (see regression report); Bash LH via crash
  matrices in comprehensive §L.

Matrix development notes (honest failures en route, all test-timing):
first run had kill-before-attestation races (@4 restart) and a Bash
trace-env propagation miss — fixed in the runner (delayed kill, extra
var plumbing, 200MB restart input); second run had ingest-completed-
before-kill races at 300 ms/@4 — resolved by 100 ms + huge input.
No production code was changed for G7D.

## Limitations

Fake-NUMA only: no physical placement, latency, or bandwidth claims
are made or implied. `move_pages`-style placement evidence is not
meaningful on uniform-distance fake nodes beyond partition identity.
