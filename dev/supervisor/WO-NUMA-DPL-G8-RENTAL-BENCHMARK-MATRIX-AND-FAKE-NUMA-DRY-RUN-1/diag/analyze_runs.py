#!/usr/bin/env python3
"""analyze_runs.py -- rental results -> tables + S10 criteria scoring.

Consumes runner outputs (runs.jsonl per outdir), the rental manifest
(cell metadata for pairing), and optionally diag.json (STREAM
ceiling) / placement-audit JSONs. Emits one markdown report:
per-cell median/min/max/MAD table, integrity-failure list, zero-copy
rung accounting, and the runbook S10 pre-registered criteria scored
exactly as written (NOT SCORED with a reason when a pair is absent --
never silently skipped).

Usage:
  analyze_runs.py --manifest BENCHMARK_MANIFEST_RENTAL.json \
      --diag diag.json --runs results-rental/runs.jsonl [...] \
      [--audit audit1.json ...] [--out REPORT.md]
"""
import argparse
import json
import statistics
import sys
from collections import defaultdict


def load_runs(paths):
    rows = []
    for p in paths:
        with open(p) as f:
            for line in f:
                line = line.strip()
                if line:
                    try:
                        rows.append(json.loads(line))
                    except Exception:
                        # Crash-truncated tail line (quota/kill mid-
                        # append): skip loudly, never die on it.
                        print(f"WARNING: skipping malformed line in {p}",
                              file=sys.stderr)
    return rows


def _ok_bit(v):
    return v is True or (isinstance(v, int) and not isinstance(v, bool)
                         and v == 1)


def _aware_attestation_invalid_reason(r):
    """Return a reason string when an aware DPL rep lacks complete,
    successful placement attestation; None for non-aware/non-DPL rows or
    fully valid aware evidence.

    Fail-closed: missing report, missing/malformed nodes, missing
    fields, unexpected node counts/ids, or any executor's mempolicy/
    affinity/start failure all invalidate aware evidence. Pin-only and
    blind treatments are exempt by design.
    """
    if r.get("mode") != "dpl" or r.get("placement", "aware") != "aware":
        return None
    reasons = []
    ev = r.get("evidence")
    if not isinstance(ev, dict):
        return "missing evidence/dpl_report"
    rep = ev.get("dpl_report")
    if not isinstance(rep, dict):
        return "missing dpl_report"
    if rep.get("mode") != "distributed-pwrite-lazy":
        reasons.append("dpl_report.mode missing or not distributed-pwrite-lazy")
    if rep.get("placement_degraded") is not False:
        reasons.append("placement_degraded not explicitly false")
    # Expected executor set: record selected_nodes/global_nodes first,
    # then the report's own declared count as a last-resort check.
    expected_ids = None
    exp_n = None
    sel = r.get("selected_nodes")
    if isinstance(sel, list) and sel:
        if not all(isinstance(x, int) and not isinstance(x, bool)
                   and x >= 0 for x in sel):
            reasons.append("malformed selected_nodes")
        elif len(set(sel)) != len(sel):
            reasons.append("duplicate selected_nodes")
        else:
            expected_ids = list(sel)
            exp_n = len(sel)
    else:
        gn = r.get("global_nodes")
        if isinstance(gn, int) and not isinstance(gn, bool) and gn > 0:
            exp_n = gn
        else:
            rn = rep.get("num_nodes")
            if isinstance(rn, int) and not isinstance(rn, bool) and rn > 0:
                exp_n = rn
            else:
                reasons.append("missing expected executor count")
    if exp_n is not None:
        for key in ("num_nodes", "executor_count"):
            if key not in rep:
                reasons.append(f"{key} missing")
                continue
            val = rep.get(key)
            if (not isinstance(val, int) or isinstance(val, bool)
                    or val != exp_n):
                reasons.append(f"{key} does not match expected {exp_n}")
        nodes = rep.get("nodes")
        if not isinstance(nodes, list) or len(nodes) != exp_n:
            nlen = len(nodes) if isinstance(nodes, list) else "missing"
            reasons.append(
                f"incomplete node records (got {nlen}, expected {exp_n})")
        else:
            seen = []
            for idx, nd in enumerate(nodes):
                if not isinstance(nd, dict):
                    reasons.append(f"node record {idx} is not an object")
                    continue
                missing = [k for k in ("node", "started", "affinity_ok",
                                       "mempolicy_ok") if k not in nd]
                if missing:
                    reasons.append(
                        f"node record {idx} missing {','.join(missing)}")
                    continue
                nid = nd.get("node")
                if (not isinstance(nid, int) or isinstance(nid, bool)
                        or nid < 0):
                    reasons.append(f"node record {idx} malformed node id")
                    continue
                if not _ok_bit(nd.get("started")):
                    reasons.append(f"node {nid} started != 1")
                if not _ok_bit(nd.get("affinity_ok")):
                    reasons.append(f"node {nid} affinity_ok != 1")
                if not _ok_bit(nd.get("mempolicy_ok")):
                    reasons.append(f"node {nid} mempolicy_ok=0 or missing")
                seen.append(nid)
            if len(set(seen)) != len(seen):
                reasons.append("duplicate node ids in dpl_report.nodes")
            if expected_ids is not None and set(seen) != set(expected_ids):
                reasons.append(
                    "dpl_report node ids do not match selected_nodes")
    return "; ".join(reasons) if reasons else None

def _mempolicy_failed(r):
    """Backward-compatible boolean: True when aware DPL placement
    attestation is invalid/absent/degraded (see reason function)."""
    return _aware_attestation_invalid_reason(r) is not None


def _condition_ok(r):
    # Output integrity AND experimental-condition validity are
    # separate gates (FULLDRY review fix): a cold-cache rep whose
    # cache drop failed is byte-exact but NOT cold evidence. An aware
    # DPL rep whose mempolicy failed is affinity-only and cannot be
    # scored as NUMA-aware placement evidence.
    if r.get("integrity_status") is not True:
        return False
    ev = r.get("evidence")
    if not isinstance(ev, dict):
        ev = {}
    if ev.get("cache_mode") == "cold":
        if ev.get("cache_drop_ok") is False:
            return False
        cd = ev.get("cache_drop")
        if cd is not None and cd != "ok":
            return False
    if _mempolicy_failed(r):
        return False
    return True


def _valid_identities(rows):
    """cid -> [repetition,...] for measured, condition-valid reps."""
    out = defaultdict(list)
    for r in rows:
        if r.get("warmup_or_measured") == "measured" and _condition_ok(r):
            out[r["benchmark_id"]].append(r.get("repetition"))
    return dict(out)


def _identity_complete(cid, valid_ids, by_id):
    """Exact repetition-identity coverage (round-9 review fix):
    count==reps is not enough — [1,2,3,4,4] for reps=5 passes a
    count check while missing rep 5. Require set equality with
    1..reps and no duplicates. Unmanifested IDs are incomplete
    whenever a manifest is supplied."""
    if not by_id:
        return len(valid_ids.get(cid, [])) > 0
    c = by_id.get(cid)
    if c is None:
        return False
    reps = c.get("reps", 0)
    got = valid_ids.get(cid, [])
    return len(got) == reps and set(got) == set(range(1, reps + 1))


def cell_table(rows):
    by = defaultdict(list)
    for r in rows:
        if r.get("warmup_or_measured") == "measured":
            by[r["benchmark_id"]].append(r)
    table = {}

    for cid, rs in sorted(by.items()):
        # Decision-grade throughput ONLY from integrity-passing reps
        # (FULLDRY review fix: failed reps with nonzero throughput
        # previously entered medians/min/max and S10 scoring). Failed
        # reps remain accounted in integrity_failures, never dropped
        # from the report's failure list.
        vals = sorted(r["bytes_per_second"] for r in rs
                      if r.get("bytes_per_second") and _condition_ok(r))
        integ_fail = sum(1 for r in rs if not r.get("integrity_status"))
        if vals:
            med = statistics.median(vals)
            mad = statistics.median([abs(v - med) for v in vals])
            table[cid] = {"n": len(vals), "median_Bps": med,
                          "min_Bps": vals[0], "max_Bps": vals[-1],
                          "mad_Bps": mad, "integrity_failures": integ_fail}
        else:
            table[cid] = {"n": 0, "integrity_failures": integ_fail}
    return table


_DEFAULTS = {"placement": "aware", "zero_copy": False,
             "input_placement": "tmpfs", "cache_mode": "warm"}


def _meta_key(c, **overrides):
    d = dict(_DEFAULTS)
    d.update(c)
    d.update(overrides)
    fields = ("mode", "frontend", "workload", "size_class", "workers",
              "global_nodes", "q_bytes", "payload_kind", "plugin_fn",
              "placement", "zero_copy", "input_placement", "cache_mode")
    return tuple(d.get(f) for f in fields)


def _find(cells, base, **want):
    """Cells whose metadata equals base's except the overridden fields."""
    for c in cells:
        norm = dict(_DEFAULTS)
        norm.update(c)
        if _meta_key(c, **want) == _meta_key(base, **want) and \
                all(norm.get(k) == v for k, v in want.items()):
            return c
    return None


def score_criteria(table, cells, diag, rows):
    out = []
    by_id = {c["benchmark_id"]: c for c in cells} if cells else {}

    # Completeness gate (round-8/9 review fixes): a cell is
    # decision-grade only with EXACT repetition-identity coverage
    # (valid measured identities == {1..reps}, no duplicates);
    # count equality alone passes [1,2,3,4,4] for reps=5. When a
    # manifest is supplied, unmanifested result IDs are excluded
    # from scoring entirely. Incomplete cells are EXCLUDED from
    # every S10 comparison and listed explicitly.
    _valid_ids = _valid_identities(rows)

    def _complete(cid):
        return _identity_complete(cid, _valid_ids, by_id)

    _candidate = set(table)
    if by_id:
        # Manifest cells with zero measured records MUST be reported as
        # incomplete — not silently omitted from the completeness gate.
        _candidate |= set(by_id)
    _incomplete = sorted(cid for cid in _candidate if not _complete(cid))
    med = {cid: v.get("median_Bps") for cid, v in table.items()
           if _complete(cid)}
    if _incomplete:
        out.append("## Completeness\n- INCOMPLETE (excluded from all "
                   "S10 scoring): " + ", ".join(
                       f"{cid} (n={table.get(cid, {}).get('n', 0)}/"
                       f"{by_id.get(cid, {}).get('reps', '?')})"
                       for cid in _incomplete) + "\n")
    _bad_reasons = {}
    for r in rows:
        if r.get("warmup_or_measured") != "measured":
            continue
        reason = _aware_attestation_invalid_reason(r)
        if reason:
            _bad_reasons.setdefault(r.get("benchmark_id"), set()).add(reason)
    if _bad_reasons:
        out.append("## Placement condition exclusions\n- aware DPL rows "
                   "excluded as NOT valid NUMA-aware placement evidence: "
                   + "; ".join(
                       f"{cid} [{', '.join(sorted(rs))}]"
                       for cid, rs in sorted(_bad_reasons.items())) + "\n")

    def delta(a, b):
        if a and b:
            return (a - b) / b * 100.0
        return None

    # 1. Locality: blind vs aware pairs (same metadata, placement differs)
    out.append("## S10-1 Locality pays? (blind vs aware)")
    scored = 0
    if cells:
        for c in cells:
            if c.get("placement") == "blind":
                twin = _find(cells, c, placement="aware")
                if twin and med.get(c["benchmark_id"]) and \
                        med.get(twin["benchmark_id"]):
                    d = delta(med[twin["benchmark_id"]],
                              med[c["benchmark_id"]])
                    scored += 1
                    out.append(f"- {twin['benchmark_id']} vs "
                               f"{c['benchmark_id']}: aware delta {d:+.1f}%")
    if not scored:
        out.append("- NOT SCORED (no complete blind/aware pair in results)")

    # 1b. Pin-only decomposition (FULLDRY round-4): locality =
    # aware - pinonly; scheduling = pinonly - blind.
    out.append("\n## S10-1b Pin-only decomposition (locality vs scheduling)")
    scored = 0
    if cells:
        for c in cells:
            if c.get("placement") == "pinonly":
                aware = _find(cells, c, placement="aware")
                blind = _find(cells, c, placement="blind")
                parts = []
                if aware and med.get(aware["benchmark_id"]) and \
                        med.get(c["benchmark_id"]):
                    parts.append("locality(aware-pinonly) %+.1f%%" % delta(
                        med[aware["benchmark_id"]], med[c["benchmark_id"]]))
                if blind and med.get(blind["benchmark_id"]) and \
                        med.get(c["benchmark_id"]):
                    parts.append("scheduling(pinonly-blind) %+.1f%%" % delta(
                        med[c["benchmark_id"]], med[blind["benchmark_id"]]))
                if parts:
                    scored += 1
                    out.append(f"- {c['benchmark_id']}: " + "; ".join(parts))
    if not scored:
        out.append("- NOT SCORED (no complete pinonly trio in results)")

    # 2. Ceiling headroom
    out.append("\n## S10-2 Ceiling headroom (% of STREAM parallel payload)")
    ceil = None
    if diag:
        try:
            ceil = diag["stream_ceiling"]["parallel"]["payload_GBps_sum"]
        except (KeyError, TypeError):
            ceil = None
    if ceil and med:
        best_cid = max((k for k, v in med.items() if v), key=lambda k: med[k])
        pct = med[best_cid] / 1e9 / ceil * 100
        out.append(f"- best cell {best_cid}: {med[best_cid]/1e6:.0f} MB/s "
                   f"= {pct:.1f}% of ceiling {ceil:.1f} GB/s")
    else:
        out.append("- NOT SCORED (diag.json STREAM ceiling missing)")

    # 3. Zero-copy rung reality
    out.append("\n## S10-3 Zero-copy rung accounting")
    rungs = defaultdict(int)
    _zc_ids = {c["benchmark_id"] for c in cells if c.get("zero_copy")} \
        if cells else None
    for r in rows:
        if _zc_ids is not None and r.get("benchmark_id") not in _zc_ids:
            continue  # non-ZC DPL reports carry the default rung too
        ev = r.get("evidence")
        rep = ev.get("dpl_report") if isinstance(ev, dict) else None
        if not isinstance(rep, dict):
            continue
        t = rep.get("transfer")
        if t:
            rungs[t] += 1
    if rungs:
        for t, n in sorted(rungs.items()):
            out.append(f"- transfer={t}: {n} runs")
    else:
        out.append("- NOT SCORED (no dpl_report.transfer in evidence)")

    # 4. Input placement (manifest-metadata twins)
    out.append("\n## S10-4 Input placement (block vs tmpfs, cold vs warm)")
    scored = 0
    if cells:
        for c in cells:
            if c.get("input_placement") == "block":
                twin = _find(cells, c, input_placement="tmpfs")
                if twin and med.get(c["benchmark_id"]) and \
                        med.get(twin["benchmark_id"]):
                    d = delta(med[c["benchmark_id"]],
                              med[twin["benchmark_id"]])
                    scored += 1
                    out.append(f"- {c['benchmark_id']} vs tmpfs twin "
                               f"{twin['benchmark_id']}: {d:+.1f}%")
    if not scored:
        out.append("- NOT SCORED (no complete block/tmpfs pair)")

    # 5. SMT (synth memcpy vs compute at cores vs 2*cores)
    out.append("\n## S10-5 SMT (synth scaling cores -> 2*cores)")
    scored = 0
    if cells:
        for c in cells:
            if "smt" in c.get("tags", []) and c.get("plugin_fn"):
                twin = _find(cells, c, workers=c["workers"] // 2)
                if twin and med.get(c["benchmark_id"]) and \
                        med.get(twin["benchmark_id"]):
                    d = delta(med[c["benchmark_id"]],
                              med[twin["benchmark_id"]])
                    scored += 1
                    out.append(f"- {c['plugin_fn']} {twin['benchmark_id']} "
                               f"-> {c['benchmark_id']}: {d:+.1f}%")
    if not scored:
        out.append("- NOT SCORED (synth SMT pairs absent)")

    # 6. Discard/legacy maturity vs DPL (same workers, mode differs)
    out.append("\n## S10-6 Legacy vs DPL (mature path check)")
    scored = 0
    if cells:
        for c in cells:
            if c.get("mode") == "dpl" and c.get("placement", "aware") == "aware" \
                    and not c.get("zero_copy"):
                # Legacy twin: same metadata except mode, and Q ignored
                # (legacy cells carry q_bytes=None; Q has no meaning
                # without DPL ingest, so a key including it never pairs).
                _cn = dict(_DEFAULTS); _cn.update(c)

                def _is_twin(t):
                    n = dict(_DEFAULTS); n.update(t)
                    return t.get("mode") == "legacy" and all(
                        n.get(f) == _cn.get(f)
                        for f in ("frontend", "workload", "size_class",
                                  "workers", "global_nodes",
                                  "payload_kind", "plugin_fn",
                                  "placement", "input_placement",
                                  "cache_mode"))
                twin = next((t for t in cells if _is_twin(t)), None)
                if twin and twin.get("mode") == "legacy" and \
                        not twin.get("zero_copy") and \
                        med.get(c["benchmark_id"]) and \
                        med.get(twin["benchmark_id"]):
                    d = delta(med[c["benchmark_id"]],
                              med[twin["benchmark_id"]])
                    scored += 1
                    out.append(f"- {c['benchmark_id']} vs legacy "
                               f"{twin['benchmark_id']}: {d:+.1f}%")
                    if scored >= 8:
                        break
    if not scored:
        out.append("- NOT SCORED (no complete legacy/DPL pair)")
    return "\n".join(out)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", nargs="+", required=True)
    ap.add_argument("--manifest")
    ap.add_argument("--diag")
    ap.add_argument("--audit", nargs="*", default=[])
    ap.add_argument("--out")
    args = ap.parse_args(argv)
    rows = load_runs(args.runs)
    table = cell_table(rows)
    cells = []
    if args.manifest:
        cells = json.load(open(args.manifest))["cells"]
    diag = json.load(open(args.diag)) if args.diag else None

    lines = ["# Rental analysis (generated by diag/analyze_runs.py)",
             f"\nruns: {len(rows)} rows, {len(table)} cells with measured reps\n",
             "| cell | n | median MB/s | min | max | MAD | integrity_fail |",
             "|---|---|---|---|---|---|---|"]
    _exp = {c["benchmark_id"]: c.get("reps", 0) for c in cells}
    _by_id = {c["benchmark_id"]: c for c in cells}
    _vids = _valid_identities(rows)
    for cid, v in sorted(table.items()):
        _tag = ""
        if _exp and not _identity_complete(cid, _vids, _by_id):
            _tag = f" (INCOMPLETE n={v['n']}/{_exp.get(cid, '?')})"
        if v["n"]:
            lines.append(f"| {cid}{_tag} | {v['n']} | {v['median_Bps']/1e6:.0f} | "
                         f"{v['min_Bps']/1e6:.0f} | {v['max_Bps']/1e6:.0f} | "
                         f"{v['mad_Bps']/1e6:.0f} | {v['integrity_failures']} |")
        else:
            lines.append(f"| {cid}{_tag} | 0 | - | - | - | - | "
                         f"{v['integrity_failures']} |")
    lines.append("\n" + score_criteria(table, cells, diag, rows))
    if args.audit:
        lines.append("\n## S10-7 Placement audits")
        for p in args.audit:
            a = json.load(open(p))
            # Preserve the audit's verdict fields (round-4 review fix:
            # per_node_pages alone hid ok/error/identity information).
            keep = {k: a.get(k) for k in
                    ("ok", "mode", "valid_pages", "pages_sampled",
                     "page_errors", "unexpected_page_errors",
                     "error_fraction", "per_node_pages", "scan",
                     "error") if k in a}
            lines.append(f"- {p}: {json.dumps(keep, sort_keys=True)}")
    else:
        lines.append("\n## S10-7 Placement audits\n- NOT SCORED "
                     "(no --audit files supplied)")
    text = "\n".join(lines) + "\n"
    if args.out:
        with open(args.out, "w") as f:
            f.write(text)
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
