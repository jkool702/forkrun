#!/bin/bash
set -u
G8=/tmp/opencode/worktrees/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1/dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1
OUT=/tmp/opencode/refresh8m
cd "$G8" || exit 1

run_batch() {
    local name="$1" cells_file="$2" pipe_args="${3:-}"
    echo "=== START $name $(date -Is) ===" >> "$OUT/driver.log"
    # shellcheck disable=SC2086
    python3 -u run_g8_benchmarks.py \
        --manifest "$G8/BENCHMARK_MANIFEST_FULLDRY.json" \
        --outdir "$G8/results-refresh8m-$name" \
        --section production --seed 20261210 --cooldown-s 1 \
        --thp-expected always $pipe_args \
        --cells "$(cat "$OUT/$cells_file")" \
        >> "$OUT/$name.log" 2>&1
    local rc=$?
    echo "$rc" > "$OUT/$name.rc"
    echo "=== END $name rc=$rc $(date -Is) ===" >> "$OUT/driver.log"
}

run_batch prod1 cells-prod1.txt
if [ -f "$OUT/prod1.rc" ] && [ "$(cat "$OUT/prod1.rc")" = "0" ]; then
    run_batch prod2 cells-prod2.txt
else
    echo "=== SKIP prod2 because prod1 rc=$(cat "$OUT/prod1.rc" 2>/dev/null) ===" >> "$OUT/driver.log"
fi
if [ -f "$OUT/prod2.rc" ] && [ "$(cat "$OUT/prod2.rc")" = "0" ]; then
    run_batch pipe cells-pipe.txt "--pipe-input"
else
    echo "=== SKIP pipe because prod2 missing/nonzero ===" >> "$OUT/driver.log"
fi
echo "=== ALL DONE $(date -Is) ===" >> "$OUT/driver.log"
