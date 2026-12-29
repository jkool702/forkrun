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
# Failure policy (FULLDRY round-4/5 review fixes): a failed iteration
# is logged and the loop CONTINUES (soak semantics), but failures are
# counted and the script exits NONZERO at the end if any iteration
# failed — a soak that silently reports success is worthless. An
# iteration fails on runner rc!=0 OR any measured rep with
# integrity_status != true in its runs.jsonl (the runner exits 0 on
# integrity failures; records are the evidence, round-5 fix).
#
# Hard stop (round-4/6 fixes): the effective deadline is
# min(now+DURATION_MIN, STOP_AT_EPOCH if set) and it bounds EXECUTION,
# not just scheduling: every runner invocation is wrapped in
# `timeout -k 15s <remaining>s`, so an iteration is killed at the
# deadline (+15s kill grace) even if it started with seconds to spare
# or runs longer than its predecessor. A deadline-killed iteration
# (rc=124/137) counts as failed. The scheduling gate (don't start
# when remaining <= last iteration duration) remains as an efficiency
# measure so the timeout rarely fires in steady state. NOTE: timeout
# signals the runner; a cell subprocess it spawned may briefly
# outlive it — the babysitter orphan audit (pgrep -f frun, exact
# PIDs) runs after the soak exits, before any new phase.
#
# Usage:
#   DURATION_MIN=180 CELLS=<ids> bash diag/soak_loop.sh
#   STOP_AT_EPOCH=$((T0_EPOCH + 7*3600 + 30*60)) DURATION_MIN=9999 CELLS=... bash diag/soak_loop.sh
# (T0_EPOCH = rental start epoch recorded at setup; NEVER derive an
# absolute deadline from launch time — `date -d 'T+7.5h'` is invalid
# GNU date syntax and its empty output previously degraded the stop
# to DURATION_MIN=9999. STOP_AT_EPOCH, when SET, is validated
# fail-closed: empty/non-numeric/past values abort with exit 2.)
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
case "$DURATION_MIN" in
  *[!0-9]*|'') echo "FATAL: DURATION_MIN must be a positive integer (got '$DURATION_MIN')" >&2; exit 2 ;;
esac
_now=$(date +%s)
_deadline=$((_now + DURATION_MIN * 60))
if [ "${STOP_AT_EPOCH+x}" = "x" ]; then
  # SET (even empty) means the operator asked for an absolute stop:
  # validate fail-closed instead of silently degrading to a long
  # DURATION_MIN (round-5 review fix).
  case "$STOP_AT_EPOCH" in
    *[!0-9]*|'')
      echo "FATAL: STOP_AT_EPOCH is set but invalid ('$STOP_AT_EPOCH');" >&2
      echo "  compute it from the recorded rental start, e.g. STOP_AT_EPOCH=\$((T0_EPOCH + 7*3600 + 30*60))" >&2
      exit 2 ;;
  esac
  if [ "$STOP_AT_EPOCH" -le "$_now" ]; then
    echo "FATAL: STOP_AT_EPOCH=$STOP_AT_EPOCH is not in the future (now=$_now)" >&2
    exit 2
  fi
  if [ "$STOP_AT_EPOCH" -lt "$_deadline" ]; then
    _deadline=$STOP_AT_EPOCH
  fi
  echo "soak hard stop: STOP_AT_EPOCH=$_deadline ($(date -d "@$_deadline" -Is 2>/dev/null || date -Is))"
  # An absolute stop that cannot be enforced is worse than none:
  # fail closed at preflight if timeout(1) is unavailable.
  if ! command -v timeout >/dev/null 2>&1; then
    echo "FATAL: STOP_AT_EPOCH set but timeout(1) unavailable; cannot enforce an execution deadline" >&2
    exit 2
  fi
fi
_i=$START_INDEX
_fails=0
_integ_total=0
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
  if command -v timeout >/dev/null 2>&1; then
    timeout -k 15s "${_remain}s" "$PY" "$G8_DIR/run_g8_benchmarks.py" \
      --manifest "$MANIFEST" --outdir "$_out" --section production \
      --seed $((SEED_BASE + _i)) --cooldown-s 2 --cells "$CELLS" \
      > "${_out}.log" 2>&1
  else
    # Unreachable when STOP_AT_EPOCH is set (preflight below exits);
    # duration-only runs degrade to scheduling-only with a warning.
    echo "WARNING: timeout(1) unavailable; deadline degrades to scheduling-only" >&2
    "$PY" "$G8_DIR/run_g8_benchmarks.py" \
      --manifest "$MANIFEST" --outdir "$_out" --section production \
      --seed $((SEED_BASE + _i)) --cooldown-s 2 --cells "$CELLS" \
      > "${_out}.log" 2>&1
  fi
  _rc=$?
  _last_secs=$(( $(date +%s) - _t0 ))
  # Integrity + coverage propagation (round-5/6 review fixes):
  # the runner exits 0 even when measured reps fail integrity
  # (failures are records), and an empty/warmup-only runs.jsonl
  # would vacuously pass a failures-only count. Inspect records
  # AND coverage: failed reps = integrity failures + missing reps
  # vs the manifest's expected measured count for CELLS. Missing/
  # unreadable records or manifest count as failure (-1).
  _integ_fails=$("$PY" -c '
import json, sys
try:
    rows = [json.loads(l) for l in open(sys.argv[1])]
    man = json.load(open(sys.argv[2]))
    want = {w for w in sys.argv[3].split(",") if w}
    by_id = {c["benchmark_id"]: c for c in man["cells"]}
    if not want or not want <= set(by_id):
        print(-1); sys.exit(0)  # unknown/misspelled requested IDs fail closed
    expected = {(cid, rep) for cid in want
                for rep in range(1, by_id[cid].get("reps", 0) + 1)}
    if not expected:
        print(-1); sys.exit(0)
except Exception:
    print(-1); sys.exit(0)
meas = [r for r in rows if r.get("warmup_or_measured") == "measured"]
bad = sum(1 for r in meas if r.get("integrity_status") is not True)
actual = [(r.get("benchmark_id"), r.get("repetition")) for r in meas]
missing = len(expected - set(actual))
unexpected = len(set(actual) - expected)
dup = len(actual) - len(set(actual))
print(bad + missing + unexpected + dup)
' "$_out/runs.jsonl" "$MANIFEST" "$CELLS" 2>/dev/null || echo -1)
  case "$_integ_fails" in
    ''|*[!0-9-]*) _integ_fails=-1 ;;
  esac
  echo "    rc=$_rc iteration_secs=${_last_secs} integrity_fails=${_integ_fails} $(date -Is)"
  if [ "$_rc" -ne 0 ] || [ "${_integ_fails:--1}" != "0" ]; then
    _fails=$((_fails + 1))
    if [ "${_integ_fails:--1}" = "-1" ]; then
      _integ_total=$((_integ_total + 1))  # unreadable records_file counts as one failed rep
    else
      _integ_total=$((_integ_total + _integ_fails))
    fi
  fi
  _i=$((_i + 1))
  _remain=$((_deadline - $(date +%s)))
  [ "$_remain" -le 0 ] && break
  _sleep=30
  [ "$_sleep" -gt "$_remain" ] && _sleep=$_remain
  sleep "$_sleep"
done
echo "soak loop done: iterations $START_INDEX..$((_i - 1)) failed_iterations=$_fails failed_reps=$_integ_total $(date -Is)"
[ "$_fails" -eq 0 ]
