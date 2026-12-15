#!/usr/bin/env bash
# fixup_validation.sh -- prep-2 fixup reruns after chain findings:
#  A2 stage0 section (binaries now built; runner resumes completed reps)
#  B2 ubuntu:24.04 FULL suite (env now passed into container)
#  D2 exactness soak with fixed config generation (5000 iterations)
set -u
REPO="$(cd "$(dirname "$0")/../../../.." && pwd)"
G8="$REPO/dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1"
OUT=/tmp/opencode/longval
export G8_FIXTURE_DIR_BLOCK="${G8_FIXTURE_DIR_BLOCK:-$HOME/g8-block-test}"
cd "$REPO"
echo "=== A2 stage0 resume $(date) ===" >> "$OUT/STATUS.txt"
python3 "$G8/run_g8_benchmarks.py" \
  --manifest "$OUT/dress-manifest.json" \
  --outdir "$OUT/dress" --section stage0 --seed 20261210 \
  >> "$OUT/A2.log" 2>&1
echo "A2 rc=$?" >> "$OUT/STATUS.txt"
echo "=== B2 ubuntu24 suite $(date) ===" >> "$OUT/STATUS.txt"
UBUNTU24_SUITE=1 bash "$G8/diag/ubuntu24_smoke.sh" >> "$OUT/B2.log" 2>&1
echo "B2 rc=$?" >> "$OUT/STATUS.txt"
echo "=== D2 soak $(date) ===" >> "$OUT/STATUS.txt"
python3 "$G8/diag/soak_exactness.py" --iterations 5000 --seed 20261214 \
  --log "$OUT/D2-soak.log" 2>/dev/null
echo "D2 rc=$?" >> "$OUT/STATUS.txt"
echo "FIXUP DONE $(date)" >> "$OUT/STATUS.txt"
