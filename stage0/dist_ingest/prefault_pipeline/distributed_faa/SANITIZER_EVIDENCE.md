# Sanitizer + watchdog evidence — distributed_faa (NEW source; baseline NOT covered)

**Standalone experiment; NOT production.** This evidence covers ONLY the new
`distributed_faa.c`. **Sanitizer coverage of the unchanged `prefault_pipeline`
baseline does NOT automatically cover this new source.** Existing baseline
tests (`test_prefault_pipeline`, 137) run separately and pass unchanged.

## Source checkpoint (exact; no changes after without rerun)
- `distributed_faa.c` sha256: `21109a265413d317f2d8835d82eeacb2c7171c52ed77850b0f60cdbb11e143c7`
- `Makefile` sha256: see `sanitizer_evidence/source_checkpoint.txt`
- `benchmarks/distributed_faa_bench.py` sha256: see checkpoint file
- `tests/*` sha256: see checkpoint file
See `sanitizer_evidence/source_checkpoint.txt`.

## Builds (strict diagnostics)
`-O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-unused-parameter
-std=gnu11 -fPIC -pthread`. Sanitizer isolated artifacts (`-asan`, `-tsan`,
`-asan-lsan`; do not clobber `all`).

## ASan + UBSan + LSan (`sanitizer_evidence/asan_ubsan_lsan.log`)
GCC `-fsanitize=address,undefined,leak -fno-sanitize-recover=all -fno-omit-frame-pointer`.
`ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1`. Sweep: all 6
combinations × claim sizes 256K/1M/4M × multi-node + tail + wraparound.
**0 errors, 0 leaks, 0 runtime errors.** New source only.

## TSan (`sanitizer_evidence/tsan.log`)
`-fsanitize=thread`. Sweep all 6 combos × multi-node + tail. **0 races.**
New source only.

## Tests
57 distributed_faa tests (architecture, policy-call counts, slot lifecycle,
EOF, ordering, reclamation, failure injection, placement, THP, shutdown,
campaign, watchdog) + 137 baseline tests. `python3 -m unittest discover`.

## External process-group watchdog smoke (`sanitizer_evidence/watchdog_smoke.log`)
`tests/test_watchdog.py`: child **ignores SIGTERM** + **blocks on stdin**;
external `timeout --signal=TERM --kill-after=2s 3s`; **NOT `--foreground`**;
**not** `communicate(timeout=...)` alone; same process group; **actual SIGKILL
escalation** observed (rc==-9/137); timeout status recorded; **no orphaned
descendants**. NOT using a dangerously short timeout for real campaigns; see
`RENTAL_MATRIX.md`.
