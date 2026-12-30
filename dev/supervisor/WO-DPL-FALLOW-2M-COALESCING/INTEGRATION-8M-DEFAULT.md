# Integration report — Fallow coalescing and 8 MiB default

## Summary

Integrated `WO-DPL-FALLOW-2M-COALESCING` into the integration branch
`WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1` and changed the
physical-Fallow default quantum from 4 KiB to **8 MiB**.

`FORKRUN_FALLOW_QUANTUM` remains a per-process user override on both the
Bash and Python frontends with all four values preserved: `4K`, `2M`, `4M`,
`8M`. Invalid/empty values are still rejected clearly; the selected quantum
is still validated as a positive multiple of the runtime base page size;
contiguous-prefix, Q-aligned punching, retry/failure, malformed-packet
fail-closed, telemetry (disabled by default), and no-final-tail-EOF behavior
are preserved from the source branch.

The 8 MiB default is a **provisional engineering choice pending physical
multi-socket validation**. No new performance claims are made; the measured
results remain the ones documented in `FINAL-REPORT.md` (which used 4 KiB as
its baseline).

## Verified source and integration state

- Source branch: `WO-DPL-FALLOW-2M-COALESCING`
  - Remote/local HEAD verified: `848736512b8684fd053f64a69fb59a95e6c75249`
  - Implementation commit: `d1cf70f909363bd7825494b3b423ed6193f16301`
  - Original baseline: `04c912ded9fbb6184e5acac4d1110b293c6a30aa`
  - Both baseline and implementation are ancestors of the source HEAD;
    source worktree was clean.
- Integration branch before changes:
  `WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`
  at `04c912ded9fbb6184e5acac4d1110b293c6a30aa` (local and remote
  verified equal). The verified integration worktree was clean after moving
  pre-existing untracked run artifacts aside to
  `/tmp/opencode/backup-WO-NUMA-untracked-04c912de/` (preserved, not
  discarded).
- No intervening commits existed on the integration branch beyond the source
  branch's baseline (`04c912de…`); the source branch applied directly on top
  of it. Integrated with a non-fast-forward merge:
  `d647a0bd` (`merge WO-DPL-FALLOW-2M-COALESCING: physical Fallow quantum coalescing`).
- The default/loadable/docs/test integration commit is the commit carrying
  this report; the final branch HEAD was pushed and verified equal to
  `origin/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1`.

## Changes made by this integration work order

### 1. `forkrun_ring.c` — 8 MiB default

- Added `FR_FALLOW_PHYS_QUANTUM_DEFAULT` = `FR_FALLOW_PHYS_QUANTUM_8M`.
- `fr_fallow_phys_select_quantum()` now selects 8 MiB when
  `FORKRUN_FALLOW_QUANTUM` is unset (`raw == NULL`).
- If the runtime base page does not divide 8 MiB (unusual page sizes), the
  existing alignment-preserving fallback uses the base page size rather than
  producing an unaligned quantum.
- All explicit tokens `4K`/`2M`/`4M`/`8M`, validation, error messages,
  alignment, contiguous-frontier, retry, malformed-packet fail-closed, and
  telemetry code from the source branch are preserved unchanged otherwise.

### 2. Bash frontend (`frun.bash`, `ring_loadables/frun.nob64.bash`)

- Added `FORKRUN_FALLOW_QUANTUM` and `FORKRUN_FALLOW_TELEMETRY` to the
  default `FORKRUN_EXTRA_VARS` forwarding list so frun's `exec -c` cleanroom
  shell preserves these environment settings for the physical-Fallow child.
  Without this, an exported override would be lost on the Bash path.
- Rebuilt all seven shipped loadable artifacts in the cached CI-equivalent
  containers using the release workflow's flags (`-O3 -flto=auto`,
  `-march=...`, stripped): x86-64 v2/v3/v4 (manylinux_2_28_x86_64),
  aarch64 (manylinux_2_28_aarch64, `-march=armv8-a+crc`), ppc64le
  (manylinux_2_28_ppc64le), s390x (manylinux_2_28_s390x), riscv64
  (fedorariscv/base). All contain the selector/default fix; glibc-floor and
  canary-version gates pass for all seven.
- Refreshed the embedded `frun.bash` loadable payloads for all seven keys
  (`x86_64_v2`, `x86_64_v3`, `x86_64_v4`, `aarch64`, `ppc64le`, `s390x`,
  `riscv64`) from the newly built `ring_loadables/forkrun-libs/` artifacts,
  and verified every decoded payload matches its artifact byte-for-byte.
- Regenerated the `ring_loadables/frun.nob64.bash` twin from the updated
  `frun.bash` (pre-b64 regions in lockstep; twin-cmp green).

### 3. Python frontend

- No Python frontend source changes were required: Python forks/execs
  children with the caller environment intact, so `FORKRUN_FALLOW_QUANTUM`
  (and telemetry path) reach the substrate's `fr_py_fallow_phys` /
  cleanroom launcher unchanged. Verified independently by:
  - `forkrun.map(..., dpl=True)` in-process E2E tests (unset + all four
    overrides), and
  - an ad-hoc multi-node cleanroom plugin run (`FORKRUN_CLEANROOM=1`,
    `FORKRUN_CLEANROOM_NUMA=1`, `nodes="@2"`, `mode="plugin"`,
    `orchestrator=False`): unset reported quantum `8388608`; `4K`/`2M`/`4M`/
    `8M` reported their exact quanta, byte-identical to the in-process
    reference, `exit_clean=1`, exact `final_limit`.

### 4. Tests (`python/tests/test_fallow_quantum.py`)

- Updated the expected unset default from 4096 to 8,388,608 bytes in the
  direct `fr_py_fallow_phys` test and in the E2E Python test.
- Updated the non-4K-base-page test (fake `sysconf(_SC_PAGESIZE)=65536`):
  explicit `4K` still rejected; explicit/2M accepted; unset default is now
  8 MiB (valid multiple of 64 KiB) and punches one full 8 MiB quantum.
- Added Python E2E coverage for **unset** (default 8 MiB) plus explicit
  `4K`, `2M`, `4M`, `8M`, checking exact bytes, DPL report totals, telemetry
  quantum/final limit/final last-punched/residual tail.
- Added `TestFallowBashFrontend` exercising `frun.bash` independently:
  - unset + all four explicit overrides on a >8 MiB non-quantum-multiple
    input through the Bash DPL physical-Fallow path; verifies exact output,
    DPL report `failed=0`/materialized bytes, and telemetry quantum,
    punched bytes, final limit/last-punched/residual tail, `punch_failures=0`,
    `exit_clean=1`.
  - invalid `FORKRUN_FALLOW_QUANTUM=2MB` rejected in Bash with clear error
    and non-zero exit, no telemetry file.
- Invalid-setting rejection and base-page alignment coverage retained.

### 5. Documentation

- `README.md`: memory-reclamation bullet documents the 8 MiB default,
  `FORKRUN_FALLOW_QUANTUM=4K|2M|4M|8M` override, preserving offsets/size,
  and provisional status pending physical multi-socket validation.
- `DOCS/DESIGN.md` §9: documents Q-aligned coalescing, default 8 MiB,
  override/validation, residual `< Q` bound, and no EOF tail flush.
- `DOCS/FLAGS.md` environment variables: added
  `FORKRUN_FALLOW_QUANTUM` (default/values/validation) and
  `FORKRUN_FALLOW_TELEMETRY` (optional JSON path, disabled by default).
- `DOCS/DOCS_ALL.md`: regenerated with `python3 tools/gen_docs_all.py`
  (`--check` green).
- `dev/supervisor/WO-DPL-FALLOW-2M-COALESCING/FINAL-REPORT.md`: added an
  integration addendum marking the historical 4 KiB baseline/default and
  pointing to this report (the historical measurements are unchanged).

## Tests run

| Check | Result |
|---|---|
| `python3 -m unittest -q test_fallow_quantum` (normal build) | **14 tests OK** (focused unit/E2E; direct + Python E2E + Bash frontend) |
| Same under ASAN+UBSAN substrate / LD_PRELOAD | **14 tests OK** |
| Broader relevant suite (all `test_dpl*`, `test_numa*`, cleanroom, abort/death/EOF, shim ABI, docs freshness/accuracy, bash gates, fault/reactor/spawn, plus `test_fallow_quantum`) | **327 tests OK, 6 skipped** |
| Additional Python cleanroom suite (`test_cleanroom`) | **79 tests OK** |
| `make -f Makefile.substrate canary` | **canary OK** (zero undefined symbols) |
| `python3 tools/check_canary_versions.py` | green (floor 4.4 over 8 artifacts) |
| `python3 tools/check_glibc_versions.py` | green (7 artifacts, floors 2.28/2.38) |
| `UNIT_TESTS/test_frun.sh` (Bash basic) | **100/100 passed** |
| `UNIT_TESTS/test_frun_security.sh` (Bash security) | **101/101 passed** |
| `bash ring_loadables/verify_x86_blobs.bash` / all-key `verify_blob_freshness.bash` | green (all 7 decoded payloads == tracked libs) |
| `python3 tools/gen_docs_all.py --check` | green (`DOCS_ALL.md is current (17 documents)`) |
| `cmp` pre-b64 `frun.bash` vs `ring_loadables/frun.nob64.bash` | locked (twin synced) |

Focused log: `integration-8m-logs/focused.log`; ASAN log:
`integration-8m-logs/asan.log`; broader log:
`integration-8m-logs/broader.log`; Bash suite logs:
`integration-8m-logs/bash-basic.log`, `integration-8m-logs/bash-security.log`;
cleanroom verification log: `integration-8m-logs/cleanroom-check.log`;
gates log: `integration-8m-logs/gates.log`.

## Deviations / scope notes

- `frun.bash` and `ring_loadables/*` are normally protected/generated files;
  updating them is **necessary** for Objective 5 (the Bash frontend embeds
  the compiled engine and strips environment variables in its `exec -c`
  cleanroom shell). The change is limited to adding the two Fallow env vars
  to the existing forwarding whitelist, refreshing the x86 loadable blobs,
  and syncing the generated nob64 twin. No substrate ABI header
  (`forkrun_ring.h`, `forkrun_substrate.h`, `forkrun_shim.h`) or unrelated
  engine/DPL/scanner/worker/orderer logic was changed.
- No change to legacy `ring_fallow_main`, orderer hole punching, scanner,
  worker, or DPL admission behavior.
- Historical benchmark conclusions in `FINAL-REPORT.md` remain scoped to
  their original 4 KiB-baseline comparisons; the 8 MiB default is not
  claimed as measured-win/optimal here.
- TSan was not run; ASAN+UBSAN was run as above. Physical multi-socket EPYC
  validation remains future work.
