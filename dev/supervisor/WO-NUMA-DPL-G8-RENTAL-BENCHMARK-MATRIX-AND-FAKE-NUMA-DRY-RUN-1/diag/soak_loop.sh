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
# Failure policy (FULLDRY round-4 review fix): a failed iteration is
# logged and the loop CONTINUES (soak semantics), but failures are
# counted and the script exits NONZERO at the end if any iteration
# failed — a soak that silently reports success is worthless.
#
# Hard stop (round-4 fix): the effective deadline is
# min(now+DURATION_MIN, STOP_AT_EPOCH if set). An iteration is only
# started if the remaining time exceeds the previous iteration's
# duration (or a first-iteration grace), and the inter-iteration
# sleep is capped to the remaining time — no one-iteration overrun.
#
# Usage:
#   DURATION_MIN=180 CELLS=<ids> bash diag/soak_loop.sh
#   STOP_AT_EPOCH=$(date -d 'T+7.5h' +%s) DURATION_MIN=9999 CELLS=... bash diag/soak_loop.sh
# Env:
#   DURATION_MIN   total loop budget in minutes (default 60)
#   STOP_AT_EPOCH  absolute stop deadline, seconds since epoch (optional)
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
_now=$(date +%s)
_deadline=$((_now + DURATION_MIN * 60))
if [ -n "${STOP_AT_EPOCH:-}" ] && [ "$STOP_AT_EPOCH" -lt "$_deadline" ]; then
  _deadline=$STOP_AT_EPOCH
  echo "soak hard stop: STOP_AT_EPOCH=$_deadline ($(date -d "@$_deadline" -Is 2>/dev/null || date -Is))"
fi
_i=$START_INDEX
_fails=0
_last_secs=0
while :; do
  _now=$(date +%s)
  _remain=$((_deadline - _now))
  # Do not start an iteration that cannot plausibly finish in budget
  # (first iteration has no estimate: require only positive remaining).
  if [ "$_remain" -le 0 ] || { [ "$_last_secs" -gt 0 ] && [ "$_remain" -le "$_last_secs" ]; }; then
    echo "soak stop: remaining=${_remain}s last_iteration=${_last_secs}s $(date -Is)"
    break
  fi
  _out="${OUT_PREFIX}-$(printf %02d "$_i")"
  mkdir -p "$(dirname "$_out")"
  echo "=== soak iteration $_i $(date -Is) outdir=$_out seed=$((SEED_BASE + _i)) remaining=${_remain}s"
  _t0=$(date +%s)
  "$PY" "$G8_DIR/run_g8_benchmarks.py" \
    --manifest "$MANIFEST" --outdir "$_out" --section production \
    --seed $((SEED_BASE + _i)) --cooldown-s 2 --cells "$CELLS" \
    > "${_out}.log" 2>&1
  _rc=$?
  _last_secs=$(( $(date +%s) - _t0 ))
  echo "    rc=$_rc iteration_secs=${_last_secs} $(date -Is)"
  [ "$_rc" -ne 0 ] && _fails=$((_fails + 1))
  _i=$((_i + 1))
  _remain=$((_deadline - $(date +%s)))
  [ "$_remain" -le 0 ] && break
  _sleep=30
  [ "$_sleep" -gt "$_remain" ] && _sleep=$_remain
  sleep "$_sleep"
done
echo "soak loop done: iterations $START_INDEX..$((_i - 1)) failures=$_fails $(date -Is)"
[ "$_fails" -eq 0 ]
