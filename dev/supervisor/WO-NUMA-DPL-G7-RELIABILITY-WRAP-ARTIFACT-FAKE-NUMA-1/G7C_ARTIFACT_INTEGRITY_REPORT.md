# G7C — Standalone vs embedded loadable integrity

**Disposition: [G7C PASS]** (x86 synchronized and verified; other-arch
artifacts classified CI-owned with the drift root cause fixed).

## Inventory / loading paths

| Artifact | Role | Selected by |
|---|---|---|
| Embedded b64 in `frun.bash` | **Runtime-required** (Bash) | cleanroom bootstrap `_forkrun_bootstrap_setup` |
| `ring_loadables/forkrun-libs/*.so` | Distribution input to CI embed job; sanitizer workflow input; glibc-version check inputs | CI only — no runtime path selects them directly |
| `python/forkrun/libforkrun_python.so` | Python substrate (ignored build artifact) | `$FORKRUN_LIB` or co-located search in `_bindings.find_substrate` |
| Cleanroom launcher | Python cleanroom path | co-located with substrate |

## Root cause of drift

1. Release workflow `build` job is triggered by `push.paths` listing
   `forkrun_ring.c`, `forkrun_substrate.h`, plugin header, META — but
   **not `distributed_pwrite_lazy.c`**, which the ring TU includes.
   Every DPL commit therefore skipped the multi-arch build + embed
   job; embedded payloads were updated by hand in dev commits while
   `forkrun-libs/*.so` stayed at the last CI auto-build (pre-DPL).
2. G6's "extractor truncates the encoder" diagnosis was **wrong**
   (re-measured in G7C: both extraction methods capture the identical
   162-line function). Real cause: G6 staging used *symlinks*;
   encoder sizes via `stat -c %s`, which on a symlink returns the
   target-path length (42), producing header `0 42` and truncating on
   decode. CI feeds regular files (`find -exec mv`) — unaffected.

## Fixes (abfd7573)

- `ring_loadables/update_frun_base64.bash`: dereference each `.so`
  (`readlink -f`) before encoding (defense for any staged tree).
- `.github/workflows/forkrun_release.yml`: add
  `distributed_pwrite_lazy.c` to build trigger paths.
- Rebuilt x86-64-v2/v3/v4 + native with exact workflow flags
  (GIT_HASH=145dc1afcf7f, pinned date/time), double-build freshness
  `cmp` OK per variant, `ring_version` loads; copied v2/v3/v4 into
  `forkrun-libs/`; regenerated embedded payloads (existing key set
  preserved) via fixed updater on regular files.
- `ring_loadables/verify_x86_blobs.bash`: decode-compare gate for the
  three x86 keys (all VERIFY-OK).
- Exported-symbol diff old→new libs: additions only
  (`ring_dpl_frontier`, `ring_dpl_launch`,
  `ring_dpl_source_identity`,
  `ring_numa_ingest_distributed_pwrite_lazy` structs), zero removals.
- Hook-free: 0× `FR_DIST_TEST_ADMISSION_TRACE`/`FR_DIST_CRASH_AT`
  strings in rebuilt .so and rebuilt Python substrate.

## Classification of remaining artifacts

- Other-arch libs (aarch64/ppc64le/s390x/riscv64): **CI-owned,
  intentionally not locally rebuilt** — canonical builds run in
  manylinux_2_28 containers for the glibc≥2.28 compat contract;
  local cross-gcc (Fedora glibc 2.43 sysroots) would break that
  contract. They remain stale on this branch until the (now-fixed)
  CI embed job runs on merge/tag; embedded map on this branch carries
  no other-arch keys (pre-existing dev state, unchanged by G7C —
  not silently selected by any x86 runtime path).
- `native` key: embedded-only, rebuilt locally here; CI staging has
  no native .so so a future CI embed will drop the (runtime-unused)
  native key — harmless churn, documented.
- Python substrate + cleanroom launcher: generated, ignored;
  rebuilt via `Makefile.substrate` (sdist excludes .so by design).

## Production smoke (synced artifacts, no test build)

- Bash stock DPL fresh (49 MB, 12000 claims): exact, rc0.
- Bash one-shot restart (pidfile STOP+SIGKILL at frontier 8,
  handler frontier capture `queue_items=8 sentinel=0`):
  exactly one replacement, exact 49 MB output, rc0.
- Ordinary UMA ingest (`-s cat`): exact.
- Python `test_dpl_frontend_parity` (fresh matrix + recovery +
  second-death + abort-in-flight) on rebuilt substrate: 8/8 OK.
