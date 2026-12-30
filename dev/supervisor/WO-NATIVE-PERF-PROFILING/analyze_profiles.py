#!/usr/bin/env python3
"""Summarize WO-NATIVE-PERF-PROFILING raw perf artifacts.

Reads cases.json + campaign-results.json and each case's perf.script /
perf stat logs, computes sample-based self/inclusive shares, role/DSO
breakdowns, timing & overhead tables, and writes:
  - results-summary.json
  - analysis-tables.md
  - artifacts-manifest.json (absolute path, size, sha256 of raw artifacts)
"""
import argparse
import collections
import hashlib
import json
import os
import re
import statistics
from pathlib import Path

HERE = Path(__file__).resolve().parent


def parse_script(path):
    blocks = []
    cur = None
    with open(path, errors="replace") as fh:
        for line in fh:
            if not line.strip():
                continue
            if line[0] != "\t":
                if cur is not None:
                    blocks.append(cur)
                h = line.strip().split()
                cur = {"pid": h[1].split("/")[0] if len(h) > 1 else "?",
                       "comm": h[0] if h else "", "frames": []}
            else:
                m = re.match(r"^\S+\s+(.*?)\s+\(([^()]*)\)\s*$", line.strip())
                if m:
                    cur["frames"].append((m.group(1), m.group(2)))
    if cur is not None:
        blocks.append(cur)
    for b in blocks:
        fr = b["frames"]
        for i, (sym, dso) in enumerate(fr):
            if dso == "inlined":
                nd = None
                for j in range(i + 1, len(fr)):
                    if fr[j][1] != "inlined":
                        nd = fr[j][1]
                        break
                if nd is None:
                    for j in range(i - 1, -1, -1):
                        if fr[j][1] != "inlined":
                            nd = fr[j][1]
                            break
                fr[i] = (sym, nd or "[unknown]")
        b["syms"] = [x[0] for x in fr]
        b["dsos"] = [x[1] for x in fr]
    return blocks


def dso_cat(dso):
    if "kernel.kallsyms" in dso:
        return "kernel"
    if "libforkrun_python.so" in dso:
        return "forkrun_engine"
    if "ml_plugin" in dso:
        return "worker_payload"
    if "libpython" in dso or os.path.basename(dso).startswith("python3"):
        return "python_runtime"
    if "libc.so" in dso:
        return "libc"
    if "libffi" in dso or "_ctypes" in dso:
        return "ctypes_bridge"
    if os.path.basename(dso) == "cat":
        return "cat_producer"
    if "ld-linux" in dso:
        return "dynamic_linker"
    return "other:" + os.path.basename(dso)


def classify_pids(blocks):
    role = {}
    for b in blocks:
        pid = b["pid"]
        syms = set(b["syms"])
        r = None
        if b["comm"] == "cat":
            r = "cat_producer"
        elif "fr_dist_executor" in syms:
            r = "dpl_ingest"
        elif "core_scanner_loop" in syms:
            r = "scanner"
        elif "ring_indexer_numa_main" in syms:
            r = "indexer"
        elif any("ring_fallow" in x or "fr_py_fallow" in x for x in syms):
            r = "fallow"
        elif any("ring_order_main" in x or "fr_py_orderer" in x for x in syms):
            r = "orderer"
        elif any("fr_py_plugin_invoke" in x or "fr_py_plugin_call" in x
                 for x in syms):
            r = "worker"
        elif any(x in ("fr_py_claim", "fr_py_ack_core", "fr_py_ack_direct",
                       "fr_py_complete", "fr_py_emit", "fr_py_emit_record",
                       "fr_py_claim_wait_poll", "do_lockfree_claim")
                 for x in syms):
            r = "worker"
        if r and pid not in role:
            role[pid] = r
        elif r == "worker" and role.get(pid) == "worker":
            role[pid] = "worker"
    for b in blocks:
        role.setdefault(b["pid"], "parent")
    return role


def caller_leaf(block):
    """First engine/cat/worker marker after the leaf (for copy attribution)."""
    for sym in block["syms"][1:]:
        if sym.startswith("fr_") or sym.startswith("ring_") or \
                sym.startswith("core_scanner") or sym in ("main",):
            return sym
    return "(other)"


def analyze_case(name, raw_root):
    blocks = parse_script(raw_root / name / "perf.script")
    total = len(blocks)
    roles = classify_pids(blocks)
    role_cnt = collections.Counter(roles[b["pid"]] for b in blocks)
    role_self = collections.defaultdict(collections.Counter)
    self_cat = collections.Counter()
    self_sym = collections.Counter()
    incl_sym = collections.Counter()
    eng_self = collections.Counter()
    eng_incl = collections.Counter()
    dso_incl = collections.Counter()
    leaf_callers = collections.defaultdict(collections.Counter)
    for b in blocks:
        if not b["dsos"]:
            continue
        leaf_sym, leaf_dso = b["syms"][0], b["dsos"][0]
        self_cat[dso_cat(leaf_dso)] += 1
        self_sym[leaf_sym] += 1
        role_self[roles[b["pid"]]][leaf_sym] += 1
        leaf_callers[leaf_sym][caller_leaf(b)] += 1
        if dso_cat(leaf_dso) == "forkrun_engine":
            eng_self[leaf_sym] += 1
        for dso in set(b["dsos"]):
            dso_incl[dso_cat(dso)] += 1
        for sym in set(b["syms"]):
            incl_sym[sym] += 1
        for sym, dso in set(zip(b["syms"], b["dsos"])):
            if dso_cat(dso) == "forkrun_engine":
                eng_incl[sym] += 1
    # rwsem / copy breakdown (sample counts)
    def sum_leaf(symbols, caller=None):
        n = 0
        for b in blocks:
            if not b["syms"] or b["syms"][0] not in symbols:
                continue
            if caller is None or caller in b["syms"]:
                n += 1
        return n
    copy_syms = {"rep_movs_alternative", "memcpy_orig", "memset_orig"}
    copy_breakdown = {
        "rep_movs_total": sum_leaf({"rep_movs_alternative"}),
        "rep_movs_by_caller": {
            c: sum_leaf({"rep_movs_alternative"}, c)
            for c in ("fr_dist_read_claim", "core_scanner_loop",
                      "fr_dist_pwrite_full_ctx", "fr_dist_transfer_pipe_chunk",
                      "ring_indexer_numa_main", "main",
                      "ring_order_main")},
        "memcpy_orig_total": sum_leaf({"memcpy_orig"}),
        "memcpy_by_caller": {
            c: sum_leaf({"memcpy_orig"}, c)
            for c in ("fr_dist_transfer_pipe_chunk", "ring_order_main",
                      "fr_py_plugin_invoke", "fr_dist_pwrite_full_ctx")},
        "kernel_init_pages_total": sum_leaf({"kernel_init_pages"}),
        "kernel_init_pages_by_caller": {
            c: sum_leaf({"kernel_init_pages"}, c)
            for c in ("fr_dist_pwrite_full_ctx", "fr_dist_transfer_pipe_chunk",
                      "main", "fr_py_plugin_invoke")},
    }
    rwsem = {
        "rwsem_spin_total": sum_leaf({"rwsem_spin_on_owner"}),
        "rwsem_spin_fallocate": sum_leaf({"rwsem_spin_on_owner"},
                                         "fallocate_punch_checked"),
        "rwsem_spin_pwrite": sum_leaf({"rwsem_spin_on_owner"},
                                      "fr_dist_pwrite_full_ctx"),
        "osq_lock_total": sum_leaf({"osq_lock"}),
        "osq_lock_fallocate": sum_leaf({"osq_lock"},
                                       "fallocate_punch_checked"),
        "osq_lock_pwrite": sum_leaf({"osq_lock"},
                                    "fr_dist_pwrite_full_ctx"),
        "fallocate_inclusive": eng_incl.get("fallocate_punch_checked", 0),
        "getenv_total": sum_leaf({"getenv"}),
        "getenv_in_claim": sum_leaf({"getenv"}, "fr_py_claim"),
        "getenv_in_ack": sum_leaf({"getenv"}, "fr_py_ack_core"),
        "getenv_in_notify": sum_leaf({"getenv"}, "fr_py_maybe_die_before_notify"),
    }
    def pct(n):
        return round(n / total * 100.0, 2) if total else 0.0
    return {
        "samples": total,
        "self_by_dso_category": {k: {"samples": v, "pct": pct(v)}
                                 for k, v in self_cat.most_common()},
        "roles": {k: {"samples": v, "pct": pct(v)}
                  for k, v in role_cnt.most_common()},
        "role_dso_categories": {
            r: {cat: sum(1 for b in blocks if roles[b["pid"]] == r
                         and b["dsos"] and dso_cat(b["dsos"][0]) == cat)
                for cat in sorted({dso_cat(b["dsos"][0]) for b in blocks
                                   if b["dsos"]})}
            for r in role_cnt},
        "role_top_self": {r: {s: c for s, c in cs.most_common(8)}
                          for r, cs in role_self.items()},
        "top_self": [{"symbol": s, "samples": c, "pct": pct(c)}
                     for s, c in self_sym.most_common(25)],
        "top_inclusive": [{"symbol": s, "samples": c, "pct": pct(c)}
                          for s, c in incl_sym.most_common(25)],
        "engine_self": [{"symbol": s, "samples": c, "pct": pct(c)}
                        for s, c in eng_self.most_common(20)],
        "engine_inclusive": [{"symbol": s, "samples": c, "pct": pct(c)}
                             for s, c in eng_incl.most_common(25)],
        "copy_and_rwsem": copy_breakdown | rwsem,
        "top_leaf_callers": {
            s: [{"caller": c, "samples": n, "pct": pct(n)}
                for c, n in leaf_callers[s].most_common(5)]
            for s, _ in self_sym.most_common(12)},
    }


def parse_perf_stat(path):
    text = Path(path).read_text(errors="replace")
    out = {}
    for line in text.splitlines():
        m = re.match(
            r"^\s*([0-9][0-9,]*|<not counted>)\s+([A-Za-z0-9_./-]+)\s+(.*)$",
            line)
        if not m:
            continue
        val, event, rest = m.groups()
        enabled = None
        em = re.search(r"\(([\d.]+)%\)\s*$", rest.strip())
        if em:
            enabled = float(em.group(1))
        try:
            num = int(val.replace(",", ""))
        except ValueError:
            num = None
        out[event] = {"raw": line.strip(), "value": num,
                      "enabled_pct": enabled}
    tm = re.search(r"^\s*([\d,.]+)\s+msec\s+task-clock", text, re.M)
    if tm:
        out["task_clock_ms"] = float(tm.group(1).replace(",", ""))
    em = re.search(r"([\d.]+) \+-\s*([\d.]+) seconds time elapsed", text)
    if em:
        out["_elapsed_s"] = float(em.group(1))
        out["_elapsed_pm_s"] = float(em.group(2))
    return out


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--artifacts-root",
                    default=str(Path.home() / "forkrun-perf-artifacts" / "04c912de"))
    ap.add_argument("--cases", default=str(HERE / "cases.json"))
    ap.add_argument("--out-dir", default=str(HERE))
    a = ap.parse_args()
    root = Path(a.artifacts_root)
    out_dir = Path(a.out_dir)
    spec = json.load(open(a.cases))
    campaign = json.load(open(root / "campaign-results.json"))
    summary = {"metadata": {k: v for k, v in campaign.items() if k != "results"},
               "cases": {}}
    for entry in campaign["results"]:
        cn = entry["case"]
        case = analyze_case(cn, root)
        u = [x["map_ns"][0] / 1e6 for x in entry["unprofiled"] if x["valid"]]
        sd = [x for x in entry["stat_d"]["map_ns"] if x]
        ss = [x for x in entry["stat_selected"]["map_ns"] if x]
        rec = entry["record"]["map_ns"][0] / 1e6 if entry["record"].get("map_ns") else None
        med = statistics.median(u) if u else None
        case["timing"] = {
            "unprofiled_map_ms": u,
            "unprofiled_median_ms": med,
            "unprofiled_min_ms": min(u) if u else None,
            "unprofiled_max_ms": max(u) if u else None,
            "unprofiled_wall_s": [x["wall_s"] for x in entry["unprofiled"]],
            "stat_d_map_ms": [round(x / 1e6, 3) for x in sd],
            "stat_d_median_ms": statistics.median(sd) / 1e6 if sd else None,
            "stat_selected_map_ms": [round(x / 1e6, 3) for x in ss],
            "stat_selected_median_ms": statistics.median(ss) / 1e6 if ss else None,
            "record_map_ms": round(rec, 3) if rec else None,
            "record_wall_s": entry["record"]["wall_s"],
            "record_map_delta_pct": round((rec - med) / med * 100, 2)
            if rec and med else None,
            "stat_selected_map_delta_pct":
                round((statistics.median(ss) / 1e6 - med) / med * 100, 2)
            if ss and med else None,
        }
        case["perf_stat_d"] = parse_perf_stat(root / cn / "perf-stat-d.log")
        case["perf_stat_selected"] = parse_perf_stat(
            root / cn / "perf-stat-selected.log")
        summary["cases"][cn] = case
    (out_dir / "results-summary.json").write_text(
        json.dumps(summary, indent=2) + "\n")

    # Human-readable tables (concise report support)
    lines = ["# Profile analysis tables (generated by analyze_profiles.py)", ""]
    lines.append("## Timing and profiler overhead (ms, G8_MAP_NS / perf map_ns)")
    lines.append("")
    lines.append("| case | unprofiled median | range | stat(-d) median | stat(selected) median | record | record vs unprofiled |")
    lines.append("|---|---:|---:|---:|---:|---:|---:|")
    for cn, c in summary["cases"].items():
        t = c["timing"]
        rng = f"{t['unprofiled_min_ms']:.1f}–{t['unprofiled_max_ms']:.1f}" if t["unprofiled_min_ms"] is not None else "-"
        lines.append(
            f"| {cn} | {t['unprofiled_median_ms']:.1f} | {rng} | "
            f"{t['stat_d_median_ms']:.1f} | {t['stat_selected_median_ms']:.1f} | "
            f"{t['record_map_ms']:.1f} | {t['record_map_delta_pct']:+.2f}% |")
    lines.append("")
    lines.append("## Samples by self DSO category (%)")
    lines.append("")
    cats = ["kernel", "libc", "python_runtime", "forkrun_engine",
            "worker_payload", "ctypes_bridge", "cat_producer",
            "dynamic_linker"]
    lines.append("| case | samples | " + " | ".join(cats) + " |")
    lines.append("|---|---:|" + "---:|" * len(cats))
    for cn, c in summary["cases"].items():
        d = c["self_by_dso_category"]
        lines.append(
            f"| {cn} | {c['samples']} | " +
            " | ".join(f"{d.get(k, {}).get('pct', 0):.1f}" for k in cats) + " |")
    lines.append("")
    lines.append("## Samples by role (%)")
    lines.append("")
    roles = ["worker", "dpl_ingest", "scanner", "fallow", "cat_producer",
             "orderer", "indexer", "parent"]
    lines.append("| case | " + " | ".join(roles) + " |")
    lines.append("|---|" + "---:|" * len(roles))
    for cn, c in summary["cases"].items():
        r = c["roles"]
        lines.append(
            f"| {cn} | " +
            " | ".join(f"{r.get(k, {}).get('pct', 0):.1f}" for k in roles) + " |")
    lines.append("")
    lines.append("## Copy / rwsem / getenv sample counts")
    lines.append("")
    keys = ["rep_movs_total", "kernel_init_pages_total", "memcpy_orig_total",
            "rwsem_spin_total", "rwsem_spin_fallocate", "rwsem_spin_pwrite",
            "osq_lock_total", "osq_lock_fallocate", "osq_lock_pwrite",
            "fallocate_inclusive", "getenv_total", "getenv_in_claim",
            "getenv_in_ack"]
    lines.append("| case | " + " | ".join(keys) + " |")
    lines.append("|---|" + "---:|" * len(keys))
    for cn, c in summary["cases"].items():
        cr = c["copy_and_rwsem"]
        lines.append(f"| {cn} | " +
                     " | ".join(str(cr.get(k, 0)) for k in keys) + " |")
    lines.append("")
    lines.append("## Top 8 self symbols per case")
    for cn, c in summary["cases"].items():
        lines.append("")
        lines.append(f"### {cn}")
        for item in c["top_self"][:8]:
            lines.append(f"- {item['symbol']}: {item['samples']} ({item['pct']:.1f}%)")
    (out_dir / "analysis-tables.md").write_text("\n".join(lines) + "\n")

    # Artifact manifest (all files under persistent root)
    man = {"root": str(root), "files": []}
    for p in sorted(root.rglob("*")):
        if p.is_file():
            man["files"].append({
                "path": str(p.resolve()),
                "size": p.stat().st_size,
                "sha256": sha256_file(p),
            })
    (out_dir / "artifacts-manifest.json").write_text(
        json.dumps(man, indent=2) + "\n")
    print(f"wrote results-summary.json, analysis-tables.md, "
          f"artifacts-manifest.json ({len(man['files'])} artifact files)")


if __name__ == "__main__":
    main()
