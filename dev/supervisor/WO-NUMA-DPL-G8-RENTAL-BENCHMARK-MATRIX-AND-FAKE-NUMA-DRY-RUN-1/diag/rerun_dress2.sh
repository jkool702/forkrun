#!/usr/bin/env bash
# rerun_dress2.sh -- Dec-18 dress rehearsal rerun for delta vs Dec-14 baseline.
# Same seed, same section order, fresh outdir. Stage0 binaries must exist.
set -u
REPO="$(cd "$(dirname "$0")/../../../.." && pwd)"
G8="$REPO/dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1"
OUT=/tmp/opencode/dress2
mkdir -p "$OUT"
export G8_FIXTURE_DIR_BLOCK="${G8_FIXTURE_DIR_BLOCK:-$HOME/g8-block-test2}"
cd "$REPO"
# Stage0 binaries (built artifacts; runbook S3 prescribes these makes)
[ -x stage0/dist_ingest/prefault_pipeline/prefault_pipeline ] || \
  make -C stage0/dist_ingest/prefault_pipeline >/dev/null 2>&1
[ -x stage0/dist_ingest/prefault_pipeline/distributed_faa/distributed_faa ] || \
  make -C stage0/dist_ingest/prefault_pipeline/distributed_faa >/dev/null 2>&1
echo "start $(date)" > "$OUT/STATUS.txt"
/usr/bin/time -v python3 "$G8/run_g8_benchmarks.py" \
  --manifest /tmp/opencode/dress2-manifest.json \
  --outdir "$OUT/dress" --section production --seed 20261210 \
  >> "$OUT/production.log" 2>&1
echo "production rc=$? $(date)" >> "$OUT/STATUS.txt"
/usr/bin/time -v python3 "$G8/run_g8_benchmarks.py" \
  --manifest /tmp/opencode/dress2-manifest.json \
  --outdir "$OUT/dress" --section stage0 --seed 20261210 \
  >> "$OUT/stage0.log" 2>&1
echo "stage0 rc=$? done $(date)" >> "$OUT/STATUS.txt"
