#!/usr/bin/env python3
"""rehearse_rental.py -- build the size-compressed dress-rehearsal manifest.

Transforms BENCHMARK_MANIFEST_RENTAL.json for a local full-mechanics
run: `large` (10 GiB) -> `medium` (256 MiB) so every cell executes
end-to-end in minutes-hours instead of a rental day, and mlbench
cells are dropped (validated separately via the wrapper smoke in
long_validation.sh; the serial competitor cell is scoped light-only
since prep-2). Reps/warmups/timeouts unchanged -- this validates
mechanics and calibrates per-cell wall time, it does not produce
headline numbers.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "BENCHMARK_MANIFEST_RENTAL.json")
DST = sys.argv[1] if len(sys.argv) > 1 else "/tmp/opencode/dress-manifest.json"

m = json.load(open(SRC))
cells = []
for c in m["cells"]:
    if c["mode"] == "mlbench":
        continue
    c = dict(c)
    if c["size_class"] == "large":
        c["size_class"] = "medium"
        c["input_bytes"] = m["sizes"]["medium"]
        c["benchmark_id"] = c["benchmark_id"].replace("large", "medium")
    cells.append(c)
out = dict(m)
out["cells"] = cells
out["dress_rehearsal"] = {"note": "large->medium, mlbench dropped; "
                                  "mechanics+timing only, not headlines",
                          "source_cells": len(m["cells"])}
with open(DST, "w") as f:
    json.dump(out, f, indent=1)
    f.write("\n")
print(f"wrote {DST}: {len(cells)} cells (from {len(m['cells'])})")
