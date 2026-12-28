#!/bin/bash
# soak_loop.sh — multi-hour sustained-throughput soak (FULLDRY).
#
# Repeatedly runs a small headline cell set into per-iteration
# outdirs until a wall-clock duration elapses. Each iteration is a
# fresh runner invocation (fresh seed, own outdir) so done-set
# skipping never collapses the soak into one batch; per-rep records
# carry cpu_freq_khz + thermal evidence from the runner. The loop
# is resumable by hand: stop it any time, restart with a later
# START_INDEX. Checkpoint-commit every ~6 iterations (babysitter §6).
#
# Usage:
#   DURATION_MIN=180 CELLS=<ids> bash diag/soak_loop.sh
# Env:
#   DURATION_MIN   total loop budget in minutes (default 60)
#   CELLS          comma-joined cell ids (required)
#   OUT_PREFIX     outdir prefix (default results-rental-soak)
#   START_INDEX    first iteration index (default 1)
#   SEED_BASE      seed base, iteration adds its index (default 20261220)
#   MANIFEST       manifest path (default $G8/BENCHMARK_MANIFEST_RENTAL.json)
#   PY             runner python (default python3; venv for mlbench cells)
#   G8_DIR         G8 supervisor dir (default: this script's parent dir)
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
G8_DIR=${G8_DIR:-$(dirname "$HERE")}
MANIFEST=${MANIFEST:-$G8_DIR/BENCHMARK_MANIFEST_RENTAL.json}
PY=${PY:-python3}
DURATION_MIN=${DURATION_MIN:-60}
OUT_PREFIX=${OUT_PREFIX:-results-rental-soak}
START_INDEX=${START_INDEX:-1}
SEED_BASE=${SEED_BASE:-20261220}
: "${CELLS:?CELLS required (comma-joined benchmark_ids)}"
cd "$(dirname "$G8_DIR")/../.." 2>/dev/null || true  # repo root when G8_DIR is dev/supervisor/<wo>
# (when invoked from the repo root the cd above is a no-op anchor)
_deadline=$(( $(date +%s) + DURATION_MIN * 60 ))
_i=$START_INDEX
while [ "$(date +%s)" -lt "$_deadline" ]; do
  _out="${OUT_PREFIX}-$(printf %02d "$_i")"
  mkdir -p "$(dirname "$_out")"
  echo "=== soak iteration $_i $(date -Is) outdir=$_out seed=$((SEED_BASE + _i))"
  "$PY" "$G8_DIR/run_g8_benchmarks.py" \
    --manifest "$MANIFEST" --outdir "$_out" --section production \
    --seed $((SEED_BASE + _i)) --cooldown-s 2 --cells "$CELLS" \
    > "${_out}.log" 2>&1
  echo "    rc=$? $(date -Is)"
  _i=$((_i + 1))
  sleep 30
done
echo "soak loop done: iterations $START_INDEX..$((_i - 1)) $(date -Is)"
