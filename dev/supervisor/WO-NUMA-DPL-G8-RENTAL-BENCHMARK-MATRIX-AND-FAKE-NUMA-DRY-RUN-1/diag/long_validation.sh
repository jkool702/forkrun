#!/usr/bin/env bash
# long_validation.sh -- prep-2 long-running validation chain (one day).
#
# Sequential stages, each logged under /tmp/opencode/longval/:
#   A dress rehearsal: full runner mechanics (production+Stage0,
#     size-compressed manifest) -- every non-mlbench cell end-to-end.
#   B ubuntu:24.04 full python suite in container.
#   C competitor wrapper smoke (serial light-scoped, pool, executor,
#     forkrun, hf, forkrun-plugin aware+dpl) at reduced records.
#   D exactness soak: 400 randomized configs, byte-exact check.
# Failures are recorded per stage; the chain always continues.
# Re-running is safe: stages A uses its own outdir (runner skips
# completed reps), C/D are idempotent.
set -u
REPO="$(cd "$(dirname "$0")/../../../.." && pwd)"
G8="$REPO/dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1"
OUT=/tmp/opencode/longval
mkdir -p "$OUT"
export G8_FIXTURE_DIR_BLOCK="${G8_FIXTURE_DIR_BLOCK:-$HOME/g8-block-test}"
cd "$REPO"

echo "=== A dress rehearsal $(date) ===" >> "$OUT/STATUS.txt"
python3 "$G8/diag/rehearse_rental.py" "$OUT/dress-manifest.json" >> "$OUT/A.log" 2>&1
/usr/bin/time -v python3 "$G8/run_g8_benchmarks.py" \
  --manifest "$OUT/dress-manifest.json" \
  --outdir "$OUT/dress" --section production --seed 20261210 \
  >> "$OUT/A.log" 2>&1
echo "A-production rc=$?" >> "$OUT/STATUS.txt"
/usr/bin/time -v python3 "$G8/run_g8_benchmarks.py" \
  --manifest "$OUT/dress-manifest.json" \
  --outdir "$OUT/dress" --section stage0 --seed 20261210 \
  >> "$OUT/A.log" 2>&1
echo "A-stage0 rc=$? done $(date)" >> "$OUT/STATUS.txt"

echo "=== B ubuntu24 suite $(date) ===" >> "$OUT/STATUS.txt"
UBUNTU24_SUITE=1 bash "$G8/diag/ubuntu24_smoke.sh" >> "$OUT/B.log" 2>&1
echo "B rc=$?" >> "$OUT/STATUS.txt"

echo "=== C competitor wrapper smoke $(date) ===" >> "$OUT/STATUS.txt"
for sysname in serial pool executor forkrun hf_datasets; do
  python3 "$G8/run_ml_bench_tier.py" --mode aware --system "$sysname" \
    --tmpdir "$OUT/comp-$sysname" --csv "$OUT/comp-$sysname.csv" \
    --records 300000 --workers 28 --variants light \
    >> "$OUT/C-$sysname.log" 2>&1
  echo "C $sysname rc=$?" >> "$OUT/STATUS.txt"
done
python3 "$G8/run_ml_bench_tier.py" --mode dpl --system forkrun-plugin \
  --tmpdir "$OUT/comp-dpl" --csv "$OUT/comp-dpl.csv" \
  --records 300000 --workers 28 --variants light --dpl-nodes 2 \
  >> "$OUT/C-dpl.log" 2>&1
echo "C dpl rc=$?" >> "$OUT/STATUS.txt"

echo "=== D exactness soak $(date) ===" >> "$OUT/STATUS.txt"
python3 "$G8/diag/soak_exactness.py" --iterations 5000 --seed 20261214 \
  --log "$OUT/D-soak.log"
echo "D rc=$?" >> "$OUT/STATUS.txt"
echo "ALL DONE $(date)" >> "$OUT/STATUS.txt"
