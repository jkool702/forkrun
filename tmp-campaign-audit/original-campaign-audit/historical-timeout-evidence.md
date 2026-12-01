# Historical timeout protection — original 168-run campaign

**Status: UNVERIFIED** (from preserved artifacts; NOT rerun; not inferred from successful completion).

## What is preserved
Original artifacts `/tmp/opencode/wt-prefault-steady-state/` (READ-ONLY; untouched): size-sweep/campaign.json + run_*.json + run_*.feeder.json + run_*.stderr.log + driver.log + driver-exit.txt; chunk-sweep/...; steady-analysis.json; CLOSEOUT. `campaign.commands` are prototype child commands, NOT the Python invocation. driver-exit `exit=0`. 

## Key issue
`run_once()` calls synchronous `feed_stdin()` BEFORE `proc.communicate(timeout=600)`. `proc.communicate(timeout=...)` timeout does NOT guard a `proc.stdin.write()` blocked on a full pipe. **Internal `communicate(timeout=600)` alone is insufficient.** A blocked feeder can prevent it being reached.

## What can't be verified
No preserved artifact captures the exact Python invocation incl GNU `timeout --signal=TERM --kill-after=...`, process-group setup, supervisor name, `setsid`, `foreground`, child pgid, or termination status of a supervisor. Shell history not preserved. Successful completion != guaranteed watchdog. **Do NOT claim original had guaranteed external process-group timeout.** (`status=unverified`.)

## New campaign (this WO)
External `timeout --signal=TERM --kill-after=10s <limit> python3 prefault_bench.py...` covers ENTIRE campaign + all prototype children (no `foreground`; child inherits group; no C change). Smoke `timeout-smoke/`: blocked non-reading child + blocked feeder -> rc=124; TERM+kill-after; <=limit+kill; no orphans. Command `timeout-smoke/command.txt`; logs; `result.json`. 

## missing artifacts
host/environment manifest not in steady-state root (v2 sibling has one); not reconstructed.
