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

# --- Round-9: identity-based completeness ---------------------------------
def _mkrows(cid, reps_list, bps):
    return [{"warmup_or_measured": "measured", "benchmark_id": cid,
             "repetition": r, "bytes_per_second": bps,
             "integrity_status": True, "evidence": {}} for r in reps_list]


_base = {"mode": "dpl", "frontend": "python-locked", "workload": "W1",
         "size_class": "large", "workers": 28, "global_nodes": 4,
         "q_bytes": 2097152, "payload_kind": "discard", "plugin_fn": None,
         "input_placement": "tmpfs", "cache_mode": "warm", "reps": 5}
_cells = []
for _cid, _pl in (("aware", "aware"), ("blind", "blind")):
    _c = dict(_base); _c["benchmark_id"] = _cid; _c["placement"] = _pl
    _cells.append(_c)
_diag = {"stream_ceiling": {"parallel": {"payload_GBps_sum": 47.23}}}

# Duplicate+missing: blind has reps [1,2,3,4,4] — count==5 passes a
# count gate, identity coverage must reject it (rep 5 missing).
_rows = _mkrows("aware", [1, 2, 3, 4, 5], 6600e6) + \
    _mkrows("blind", [1, 2, 3, 4, 4], 6000e6)
_out = mod.score_criteria(mod.cell_table(_rows), _cells, _diag, _rows)
assert "blind (n=5/5)" in _out and "INCOMPLETE" in _out, _out[:800]
assert "aware delta" not in _out, _out[:800]

# Unmanifested ghost with huge throughput must not enter scoring
# (in particular not S10-2 best-cell) when a manifest is supplied.
_rows = _mkrows("aware", [1, 2, 3, 4, 5], 1000e6) + \
    _mkrows("ghost", [1, 2, 3], 20e9)
_out = mod.score_criteria(mod.cell_table(_rows), [_cells[0]], _diag, _rows)
assert "ghost (n=3/?)" in _out, _out[:800]
assert "best cell ghost" not in _out, _out[:800]
assert "best cell aware" in _out, _out[:800]

# --- G8: aware DPL with failed memory policy is NOT NUMA-aware evidence ---
def _aware_row(cid, rep, bps, mp_ok, placement="aware", mode="dpl"):
    return {"warmup_or_measured": "measured", "benchmark_id": cid,
            "repetition": rep, "bytes_per_second": bps,
            "integrity_status": True, "mode": mode, "placement": placement,
            "evidence": {"dpl_report": {
                "placement_degraded": mp_ok == 0,
                "nodes": [{"node": n, "mempolicy_ok": mp_ok}
                          for n in range(2)]}}}

_rows = [dict(_aware_row("aware", r, 1000e6, 0),
              warmup_or_measured="measured") for r in (1, 2, 3)]
_t = mod.cell_table(_rows)
assert _t["aware"]["n"] == 0, _t
_out = mod.score_criteria(_t, [_cells[0]], _diag, _rows)
assert "Placement condition exclusions" in _out, _out[:800]
assert "mempolicy_ok=0" in _out, _out[:800]
# Pin-only and healthy-aware reps remain usable.
_rows2 = [_aware_row("aware", 1, 1000e6, 1),
          _aware_row("pin", 1, 900e6, 0, placement="pinonly")]
assert mod.cell_table(_rows2)["aware"]["n"] == 1
assert mod.cell_table(_rows2)["pin"]["n"] == 1
_rows3 = [dict(_aware_row("aware", r, 1000e6, 0),
               warmup_or_measured="measured") for r in (1, 2, 3)]
assert "INCOMPLETE" in mod.score_criteria(
    mod.cell_table(_rows3), [_cells[0]], _diag, _rows3)

print("analyze_runs integrity-filter regression test PASSED")
