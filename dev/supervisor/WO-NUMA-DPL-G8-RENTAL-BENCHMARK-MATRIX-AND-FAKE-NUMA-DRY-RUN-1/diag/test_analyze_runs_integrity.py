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

# --- G8: aware DPL placement attestation is fail-closed ---------------
def _report(selected=(0, 1), mp_ok=1, **overrides):
    d = {
        "mode": "distributed-pwrite-lazy",
        "executor_count": len(selected),
        "num_nodes": len(selected),
        "placement_degraded": bool(mp_ok == 0),
        "nodes": [{"node": n, "started": 1, "affinity_ok": 1,
                   "mempolicy_ok": mp_ok} for n in selected],
    }
    d.update(overrides)
    return d


def _aware_row(cid, rep_id, bps, mp_ok=1, placement="aware", mode="dpl",
               selected=(0, 1), report=None, global_nodes=None):
    sel = list(selected)
    return {
        "warmup_or_measured": "measured", "benchmark_id": cid,
        "repetition": rep_id, "bytes_per_second": bps,
        "integrity_status": True, "mode": mode, "placement": placement,
        "selected_nodes": sel,
        "global_nodes": (global_nodes if global_nodes is not None
                         else len(sel)),
        "evidence": {"dpl_report": (_report(sel, mp_ok)
                                    if report is None else report)},
    }


# Explicit degraded mempolicy: excluded from medians and listed.
_rows = [_aware_row("aware", r, 1000e6, mp_ok=0) for r in (1, 2, 3)]
_t = mod.cell_table(_rows)
assert _t["aware"]["n"] == 0, _t
_out = mod.score_criteria(_t, [_cells[0]], _diag, _rows)
assert "Placement condition exclusions" in _out, _out[:800]
assert "mempolicy_ok=0" in _out, _out[:800]

# Healthy aware (including noncontiguous selected nodes) is usable;
# pin-only is exempt from aware attestation requirements.
_rows2 = [_aware_row("aware", 1, 1000e6, mp_ok=1, selected=(1, 3),
                     global_nodes=4),
          _aware_row("pin", 1, 900e6, mp_ok=0, placement="pinonly",
                     selected=(0, 1), report={})]
assert mod.cell_table(_rows2)["aware"]["n"] == 1
assert mod.cell_table(_rows2)["pin"]["n"] == 1

# Missing / malformed / incomplete attestation is fail-closed too.
_bad_rows = [
    # missing dpl_report
    {"warmup_or_measured": "measured", "benchmark_id": "bad-missing",
     "repetition": 1, "bytes_per_second": 1e9, "integrity_status": True,
     "mode": "dpl", "placement": "aware", "selected_nodes": [0, 1],
     "global_nodes": 2, "evidence": {}},
    # dpl_report wrong type
    {"warmup_or_measured": "measured", "benchmark_id": "bad-type",
     "repetition": 1, "bytes_per_second": 1e9, "integrity_status": True,
     "mode": "dpl", "placement": "aware", "selected_nodes": [0, 1],
     "global_nodes": 2, "evidence": {"dpl_report": "nope"}},
    # missing nodes / empty nodes
    _aware_row("bad-nodes-missing", 1, 1e9,
               report=_report(selected=(0, 1), nodes=None)),
    _aware_row("bad-nodes-empty", 1, 1e9,
               report=_report(selected=(0, 1), nodes=[])),
    # fewer node records than expected executors
    _aware_row("bad-truncated", 1, 1e9, selected=(0, 1, 2),
               report=_report(selected=(0, 1))),
    # node record missing required fields
    _aware_row("bad-field-missing", 1, 1e9,
               report=_report(selected=(0, 1), nodes=[
                   {"node": 0, "started": 1, "affinity_ok": 1},
                   {"node": 1, "started": 1, "affinity_ok": 1,
                    "mempolicy_ok": 1}])),
    # node ids do not match selected_nodes
    _aware_row("bad-node-id", 1, 1e9, selected=(1, 3),
               report=_report(selected=(0, 1))),
    # top-level degraded missing/true
    _aware_row("bad-degraded-missing", 1, 1e9,
               report={k: v for k, v in _report(selected=(0, 1)).items()
                       if k != "placement_degraded"}),
    _aware_row("bad-degraded-true", 1, 1e9,
               report=_report(selected=(0, 1),
                              placement_degraded=True)),
    # report count mismatch
    _aware_row("bad-count", 1, 1e9,
               report=_report(selected=(0, 1), num_nodes=3)),
    # required report schema keys missing
    _aware_row("bad-missing-mode", 1, 1e9,
               report={k: v for k, v in _report(selected=(0, 1)).items()
                       if k != "mode"}),
    _aware_row("bad-missing-num-nodes", 1, 1e9,
               report={k: v for k, v in _report(selected=(0, 1)).items()
                       if k != "num_nodes"}),
    _aware_row("bad-missing-executor-count", 1, 1e9,
               report={k: v for k, v in _report(selected=(0, 1)).items()
                       if k != "executor_count"}),
]
for r in _bad_rows:
    tbl = mod.cell_table([r])
    assert tbl[r["benchmark_id"]]["n"] == 0, (r["benchmark_id"], tbl)
    sc = mod.score_criteria(tbl, None, None, [r])
    assert r["benchmark_id"] in sc and "excluded" in sc, (
        r["benchmark_id"], sc[:800])
# Blind rows are exempt from aware attestation.
_blind = _aware_row("blind-missing", 1, 1e9, placement="blind",
                    report={})
assert mod.cell_table([_blind])["blind-missing"]["n"] == 1

# All-invalid aware cell is incomplete in scoring.
_rows3 = [_aware_row("aware", r, 1000e6, mp_ok=0) for r in (1, 2, 3)]
assert "INCOMPLETE" in mod.score_criteria(
    mod.cell_table(_rows3), [_cells[0]], _diag, _rows3)

# Manifest cell with ZERO measured records is enumerated incomplete.
_zero_cells = [dict(_base, benchmark_id="zero-cell", placement="aware",
                    reps=4)]
_out_zero = mod.score_criteria({}, _zero_cells, None, [])
assert "zero-cell (n=0/4)" in _out_zero, _out_zero
assert "INCOMPLETE" in _out_zero, _out_zero

print("analyze_runs integrity-filter regression test PASSED")
