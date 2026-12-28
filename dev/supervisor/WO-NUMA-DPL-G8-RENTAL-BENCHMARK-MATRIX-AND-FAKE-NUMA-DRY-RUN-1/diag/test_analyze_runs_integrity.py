#!/usr/bin/env python3
"""Regression test: integrity-failed reps must not enter medians.

Reviewer-found defect (FULLDRY follow-up): cell_table() previously
took every nonzero bytes_per_second into median/min/max regardless
of integrity_status. A failed rep with high throughput could move a
cell median and every downstream S10 comparison.
"""
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "analyze_runs", os.path.join(HERE, "analyze_runs.py"))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


def rep(bps, ok):
    return {"warmup_or_measured": "measured", "benchmark_id": "c1",
            "bytes_per_second": bps, "integrity_status": ok}


rows = [
    rep(100e6, True),
    rep(102e6, True),
    rep(98e6, True),
    rep(900e6, False),   # failed rep, huge throughput: must be excluded
    rep(950e6, False),
    {"warmup_or_measured": "warmup", "benchmark_id": "c1",
     "bytes_per_second": 500e6, "integrity_status": True},
]
t = mod.cell_table(rows)
assert t["c1"]["n"] == 3, t
assert t["c1"]["median_Bps"] == 100e6, t
assert t["c1"]["max_Bps"] == 102e6, t
assert t["c1"]["integrity_failures"] == 2, t

# All-failed cell: no decision-grade values, failures still counted.
rows2 = [rep(100e6, False), rep(110e6, False)]
t2 = mod.cell_table(rows2)
assert t2["c1"]["n"] == 0 and t2["c1"]["integrity_failures"] == 2, t2
assert "median_Bps" not in t2["c1"], t2

print("analyze_runs integrity-filter regression test PASSED")
