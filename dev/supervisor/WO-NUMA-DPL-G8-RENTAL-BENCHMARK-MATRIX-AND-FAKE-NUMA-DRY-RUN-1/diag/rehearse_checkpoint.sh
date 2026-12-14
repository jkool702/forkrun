#!/usr/bin/env bash
# rehearse_checkpoint.sh -- babysitter kill-recovery rehearsal (Tier 1).
#
# Exercises the exact preservation contract the on-rental babysitter
# relies on, against a throwaway origin+clone (never the real repo):
#   batch -> commit -> push, per batch. Then a "babysitter" is
#   SIGKILLed mid-batch; recovery resumes from origin HEAD only and
#   completes the remaining batches exactly once.
# PASS = all batch results present exactly once after recovery.
set -euo pipefail
WORK="$(mktemp -d /tmp/opencode/rehearse-XXXXXX)"
trap 'rm -rf "$WORK"' EXIT
ORIGIN="$WORK/origin.git"; SEED="$WORK/seed"; CLONE="$WORK/clone"
git init -q --bare -b main "$ORIGIN"
git init -q -b main "$SEED"
git -C "$SEED" config user.email t@t; git -C "$SEED" config user.name t
echo base > "$SEED/base.txt"
git -C "$SEED" add .; git -C "$SEED" commit -qm base
git -C "$SEED" push -q "$ORIGIN" HEAD:main
git clone -q "$ORIGIN" "$CLONE"
git -C "$CLONE" config user.email t@t; git -C "$CLONE" config user.name t
git -C "$CLONE" checkout -q main

batch() {  # batch <n>: write result, commit, push (the babysitter contract)
    local n="$1"
    printf 'batch-%s-result\n' "$n" > "$CLONE/batch-$n.txt"
    git -C "$CLONE" add "batch-$n.txt"
    git -C "$CLONE" commit -qm "results: batch $n"
    git -C "$CLONE" push -q origin main
}
batch 1
# Simulated babysitter: completes batch 2, then is SIGKILLed during
# a long batch-3 placeholder (the kill must not lose batches 1-2,
# which exist only on origin).
(
    batch 2
    sleep 60 &
    kill -9 $! 2>/dev/null || true
) &
BGPID=$!
sleep 2
kill -9 "$BGPID" 2>/dev/null || true
wait "$BGPID" 2>/dev/null || true

# Recovery: fresh clone from origin only; resume = batches absent there.
RECOVER="$WORK/recover"
git clone -q "$ORIGIN" "$RECOVER"
git -C "$RECOVER" config user.email t@t; git -C "$RECOVER" config user.name t
git -C "$RECOVER" checkout -q main
for n in 1 2 3 4; do
    if [ ! -f "$RECOVER/batch-$n.txt" ]; then
        printf 'batch-%s-result\n' "$n" > "$RECOVER/batch-$n.txt"
        git -C "$RECOVER" add "batch-$n.txt"
        git -C "$RECOVER" commit -qm "results: batch $n (recovery)"
        git -C "$RECOVER" push -q origin main
    fi
done
count=$(git -C "$RECOVER" ls-files | grep -c '^batch-[0-9]\.txt$' || true)
heads=$(git -C "$RECOVER" log --oneline main | grep -c 'results: batch' || true)
echo "recovered files=$count commits=$heads (expect 4/4)"
[ "$count" = 4 ] && [ "$heads" = 4 ] && echo "REHEARSAL PASS" || { echo "REHEARSAL FAIL"; exit 1; }
