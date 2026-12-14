#!/usr/bin/env bash
# perf_wrap.sh -- perf counters with graceful degradation (Tier 1).
#
# Usage: perf_wrap.sh <out-prefix> -- <cmd...>
# Writes <out-prefix>.perf.txt (raw perf stat) and
# <out-prefix>.perf.json (parsed subset). If perf is absent or the
# PMU is restricted (common in VMs), records {"available": false,
# "reason": ...} and runs the command WITHOUT counters -- the cell
# measurement must never depend on perf being usable.
set -u
OUT="${1:?usage: perf_wrap.sh <out-prefix> -- <cmd...>}"
[ "${2:-}" = "--" ] && shift 2
EVENTS="cycles,instructions,cache-misses,cache-references,context-switches,cpu-migrations,page-faults"
if ! command -v perf >/dev/null 2>&1; then
    printf '{"available": false, "reason": "perf not installed"}\n' > "$OUT.perf.json"
    exec "$@"
fi
# Probe: can this host open the counters at all?
if ! perf stat -e cycles -- true >/dev/null 2>&1; then
    printf '{"available": false, "reason": "perf stat probe failed (PMU restricted?)"}\n' > "$OUT.perf.json"
    exec "$@"
fi
perf stat -e "$EVENTS" -o "$OUT.perf.txt" -- "$@" 2>/dev/null
rc=$?
python3 - "$OUT" "$rc" <<'PY'
import json, re, sys
out, rc = sys.argv[1], int(sys.argv[2])
vals = {}
try:
    for line in open(out + ".perf.txt"):
        m = re.match(r"\s*([\d,]+)\s+(\S+)", line)
        if m:
            v = m.group(1).replace(",", "")
            if v.isdigit():
                vals[m.group(2)] = int(v)
except OSError:
    pass
res = {"available": bool(vals), "cmd_rc": rc, "events": vals}
if vals.get("cycles") and vals.get("instructions"):
    res["ipc"] = round(vals["instructions"] / vals["cycles"], 3)
with open(out + ".perf.json", "w") as f:
    json.dump(res, f, indent=1, sort_keys=True)
PY
exit "$rc"
