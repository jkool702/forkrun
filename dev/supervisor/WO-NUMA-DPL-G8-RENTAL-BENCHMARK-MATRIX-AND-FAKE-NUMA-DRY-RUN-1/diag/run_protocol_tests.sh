#!/usr/bin/env bash
# G8 protocol regression gate: single standard invocation for the
# selector/runner/recovery/analyzer/resource-guard tests.
#
# Any change to protocol machinery (gen_manifest.py, run_g8_benchmarks.py,
# run_ml_bench_tier.py, analyze_runs.py, resource_guard.py, perf/flamegraph
# profile or fixture-prefetch scripts, soak/checkpoint scripts, or their
# selectors/evidence schema) MUST run this wrapper and
# include its output in the change report.  Failures propagate: this
# script is `set -euo pipefail`; never append `|| true`.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tests=(
    test_selectors.py
    test_runs_recovery.py
    test_analyze_runs_integrity.py
    test_resource_guards.py
    test_perf_flamegraph.py
)
for t in "${tests[@]}"; do
    echo "=== G8 protocol: $t ==="
    python3 "$HERE/$t"
done
echo "G8 PROTOCOL TESTS PASSED (${#tests[@]}/${#tests[@]})"
