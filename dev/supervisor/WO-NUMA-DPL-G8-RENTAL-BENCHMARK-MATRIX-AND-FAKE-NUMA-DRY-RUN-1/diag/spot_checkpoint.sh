#!/bin/bash
# spot_checkpoint.sh — C7a spot babysitter daemon: periodic
# commit+push of rental results + EC2 spot termination watcher.
#
# Why: spot instances can be terminated with ~2 min warning at any
# time. Results that exist only on the box are lost. This daemon:
#   1. Every INTERVAL_S (default 300): stages STATUS.md + per-outdir
#      runs.jsonl/summary.json/env.json (NOT tmp/ scratch, NOT driver
#      .py files — all regenerable) + top-level result logs/audits,
#      commits if changed, pushes. Runner flushes runs.jsonl per
#      rep (run_g8_benchmarks jf.flush()) so snapshots are safe;
#      the tolerant loader recovers a torn final line on resume.
#   2. Every POLL_S (default 30): polls IMDSv2 spot termination-time.
#      On notice: final checkpoint push immediately (bounded by
#      PUSH_TIMEOUT_S), writes PREEMPTED.txt, exits 0.
#
# Launch (tmux, from repo root, Phase 0):
#   tmux new-session -d -s ckpt "bash diag/spot_checkpoint.sh 2>&1 | tee results-rental-checkpoint.log"
# (path relative to G8 dir; adjust to invocation location)
#
# Env: INTERVAL_S=300 POLL_S=30 PUSH_TIMEOUT_S=90
#      BRANCH (default: current branch), REMOTE (default origin)
set -u
INTERVAL_S=${INTERVAL_S:-300}
POLL_S=${POLL_S:-30}
PUSH_TIMEOUT_S=${PUSH_TIMEOUT_S:-90}
REMOTE=${REMOTE:-origin}
BRANCH=${BRANCH:-$(git rev-parse --abbrev-ref HEAD 2>/dev/null)}
[ -n "$BRANCH" ] && [ "$BRANCH" != "HEAD" ] || { echo "FATAL: cannot determine branch" >&2; exit 2; }
STATUS=dev/supervisor/WO-NUMA-DPL-RENTAL-PREP-1/STATUS.md

checkpoint() {
  local why="$1"
  local files=()
  [ -f "$STATUS" ] && files+=("$STATUS")
  # per-outdir evidence files (never tmp/ scratch or drivers/)
  while IFS= read -r f; do files+=("$f"); done < <(
    find results-rental-* results-preflight* results-smoke \
         -maxdepth 1 \( -name 'runs.jsonl' -o -name 'summary.json' \
                        -o -name 'env.json' \) 2>/dev/null)
  # compact perf/flamegraph profile artifacts (raw perf.data stays in tmp/)
  while IFS= read -r f; do files+=("$f"); done < <(
    find results-rental-perf* -maxdepth 4 -type f \
         \( -name '*.svg' -o -name '*.folded.gz' \
            -o -name '*.self.txt' -o -name 'meta.json' \) 2>/dev/null)
  while IFS= read -r f; do files+=("$f"); done < <(
    ls results-*.log audit-*.json PREEMPTED.txt 2>/dev/null)
  [ ${#files[@]} -eq 0 ] && return 0
  git add -- "${files[@]}" >/dev/null 2>&1
  if git diff --cached --quiet; then
    echo "[ckpt $(date -Is)] $why: no changes"
    return 0
  fi
  git commit -q -m "rental checkpoint $(date -u +%Y-%m-%dT%H:%M:%SZ) ($why)" || return 1
  if timeout "$PUSH_TIMEOUT_S" git push -q "$REMOTE" "$BRANCH" 2>/dev/null; then
    echo "[ckpt $(date -Is)] $why: pushed $(git rev-parse --short HEAD)"
  else
    echo "[ckpt $(date -Is)] $why: PUSH FAILED (will retry next cycle)"
    return 1
  fi
}

termination_notice() {
  local tok code body
  tok=$(curl -s -m 3 -X PUT -H "X-aws-ec2-metadata-token-ttl-seconds: 600" \
        http://169.254.169.254/latest/api/token 2>/dev/null) || return 1
  [ -n "$tok" ] || return 1
  body=$(curl -s -m 3 -w '\n%{http_code}' \
        -H "X-aws-ec2-metadata-token: $tok" \
        http://169.254.169.254/latest/meta-data/spot/termination-time 2>/dev/null) || return 1
  code=$(printf '%s' "$body" | tail -n1)
  [ "$code" = "200" ] && { printf '%s' "$body" | head -n1; return 0; }
  return 1
}

echo "[ckpt $(date -Is)] spot_checkpoint start branch=$BRANCH interval=${INTERVAL_S}s poll=${POLL_S}s"
_last=$(date +%s)
while :; do
  if _when=$(termination_notice); then
    echo "[ckpt $(date -Is)] SPOT TERMINATION NOTICE: $_when"
    echo "spot termination notice: $_when at $(date -Is)" > PREEMPTED.txt
    checkpoint "spot-notice"
    echo "[ckpt $(date -Is)] final push attempted; exiting"
    exit 0
  fi
  _now=$(date +%s)
  if [ $((_now - _last)) -ge "$INTERVAL_S" ]; then
    checkpoint "interval"
    _last=$(date +%s)
  fi
  sleep "$POLL_S"
done
