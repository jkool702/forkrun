# WO-NUMA-PREFAULT-CAMPAIGN-AUDIT-AND-CHUNK-CONFIRMATION-1 closeout

## Identity
- starting `WO-NUMA-PREFAULT-STEADY-STATE-AND-INSTRUMENTATION-COST-1` `c26948a476c43a26b74531b12d90021beccb30b5`
- final `WO-NUMA-PREFAULT-CAMPAIGN-AUDIT-AND-CHUNK-CONFIRMATION-1` `612942b4ba999f3e003eb1e2afae6d623c5a9698` (+docs)
- C source blob start==finish `04d568fce84d76c929b9478abe2605818d0892ec`; `prefault_pipeline.c` UNCHANGED; `git diff c26948a4 <final> -- prefault_pipeline.c` empty. no production/frozen; no `dist_ingest.c`/`dist_ingest.h`; no merge; no rental; no Gate1.
- prefault_bench blob start `e6eb84d19c490e2d0cacabdfdede115720317441` -> finish `39020d35678e70793f85d4e2e00e8c088e278256`.
- affinity sanitizer `f497a4951ea44fcff42e53e82ad1df1d9568fa85`; steady sanitizer `7e963de27aceb5ac9701c2a36da714f2732962c3`. C unchanged -> prior C sanitizer applies; NOT claim Python changes sanitizer-tested.

## 1 Offline audit (read-only; not rerun; not altered)
original `/tmp/opencode/wt-prefault-steady-state` untouched. size-sweep {'expected': 120, 'actual': 120, 'valid': 120}; chunk-sweep {'expected': 48, 'actual': 48, 'valid': 48}; combined {'expected': 168, 'actual': 168, 'valid': 168}; duplicates0; malformed0; unique; mode-mismatch 0; full known-answer 60; diagnostic disabled 108; `all_runs_valid` cross-checked not trusted. `original-campaign-audit/`.
**missing:** ['host/environment manifest NOT found inside /tmp/opencode/wt-prefault-steady-state (v2 sibling has host-manifest.txt; not reconstructed)']. not reconstructed.

## 2 Historical timeout
**UNVERIFIED.** original `communicate(timeout=600)` can't guard synchronous `feed_stdin` blocked `stdin.write`. no preserved exact GNU timeout invocation/flags/process-group/supervisor/exit; successful completion != guaranteed watchdog. `historical-timeout-evidence.md`. not rerun.

## 3 Driver validation
`_valid_campaign_run`+`_run_valid`+`_integrity_ok`: requested==C `integrity_mode`; `byte_integrity_checks`/`checksums_enabled`/`consumed_stream_checksum_enabled`; `input_checksum_ops`/`consumer_slot_checksum_ops`/`consumer_stream_checksum_ops`+timings; diagnostic zero; full nonzero + known-answer `_KNOWN_FNV1A64`; accounting+layout+capacity+process; fail closed; invalid kept + nonzero. tests + mixed. **Python-only; C not sanitizer-tested.**
external `timeout --signal=TERM --kill-after=10s 30m python3 prefault_bench...` covers whole driver+children; not foreground; child inherits group; no C.
**timeout smoke** `timeout-smoke/`: blocked non-reading child + blocked feeder -> `timeout rc=124`, TERM+kill-after ~5s(<=5+10), no orphans; command+logs. `timeout --kill-after=10s 5s`.

## 4 80-run chunk confirmation
`chunk-confirmation/`. **no original repeat; not pooled.**
- i9 `numa=fake=4`; nodes 0-3; `cpulist=0-27` each; `affinity_cpu_count=28`,`effective_cpu_mask_hex=0fffffff...`,`effective_mempolicy=2`. recorded; no material change; `observed_cpu`. **fake-NUMA not physical.**
- slots=8(4x2) slot=2MiB ring=16MiB workers=1 cont no-sleep 4 modes diagnostic seed1234 balanced randomized; `--continuous-chunk-size 262144,4194304` independent of `--burst-size`. `_PATTERN`.
- **1GiB 40 + 4GiB 40 = 80 expected/actual/valid; `all_runs_valid`.** no broken-pipe; exact bytes; cap; layout; no quarantine; no invalid. external timeout `30m`. raw json+feeder+stderr+driver+exit preserved.
- chunk count records; gen; write/flush; feeder; C-input-wait; slot-wait. write/flush NOT pure backpressure; broken-pipe NOT backpressure. `_run_valid`+`_integrity`.

## 5 analysis (`analysis.json`,`summary.md`,`per-run-validation.json`)
per size+mode+chunk per-rep + med/min/max/stdev/cv + **paired 256KiB/4MiB**; verdicts `256KiB-better|4MiB-better|indistinguishable`.
**pipeline 1GiB ratio 1.190; 4GiB 1.207; both `256KiB-better`.**
**recommendation: provisional 256KiB for subsequent prototype campaigns.** NOT change default; NOT claim universal.

## honest distinctions
diagnostic!=full integrity; synthetic consumer not prod scanner/batch/global-pool; `uma_direct` standalone not full-stack prod; fake-NUMA not physical; `thread_join_ns` waiting not pure overhead; `hole_punch_ns_success` normal consumer reclaim not every cleanup fallocate; summed worker!=union wall; **not pooled v1/v2/256MiB**.

## verification
no C change; **137**; **355**; stage0+numa; audit rc=0; prior C sanitizer applies (not Python); clean+pushed. `/tmp/opencode/wt-prefault-campaign-audit/`.

**No production, merge, rental, Gate1. Stop after closeout.**
