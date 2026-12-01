# Original 168-run campaign audit (read-only)

valid 168/168 (expected 168); size {'expected': 120, 'actual': 120, 'valid': 120}; chunk {'expected': 48, 'actual': 48, 'valid': 48}; duplicates 0; malformed 0; mode mismatches 0; full known-answer 60; diagnostic correctly disabled 108.

**historical timeout: unverified.** original 168-run campaign.json/driver-log/driver-exit do NOT preserve exact GNU timeout invocation/flags; communicate(timeout) insufficient for blocked feed_stdin; do not infer from successful completion

## missing artifacts
['host/environment manifest NOT found inside /tmp/opencode/wt-prefault-steady-state (v2 sibling has host-manifest.txt; not reconstructed)']

## integrity findings
original runs already carry C `integrity_mode`/flags/counters; `_run_valid` previously did NOT check requested==reported -> gap now closed (Section 3). No original run is invalid; correctly validated + insufficient-evidence tracked in per-run-validation.json. diagnostic != checksum pass. full FNV == independent known answer. 

## provenance
affinity sanitizer `f497a4951ea44fcff42e53e82ad1df1d9568fa85`; steady sanitizer `7e963de27aceb5ac9701c2a36da714f2732962c3`; current C blob `04d568fce84d76c929b9478abe2605818d0892ec`; starting `c26948a476c43a26b74531b12d90021beccb30b5`. original NOT modified.
