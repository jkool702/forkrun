#!/usr/bin/env python3
"""Analyze the WO-DPL-FALLOW-2M-COALESCING benchmark/profiling artifacts.

Reads the committed raw JSONLs under results/ and the raw perf.script files
from the private artifacts directory; writes compact summary.json and
analysis-tables.md next to this script.
"""
import collections
import json
import os
import re
import statistics
from pathlib import Path

HERE = Path(__file__).resolve().parent
RESULTS = HERE / "results"
ART = Path("/home/anthony/forkrun-fallow-2m-artifacts/04c912de")
POLICIES = ["baseline", "4K", "2M", "4M", "8M"]
CASES = ["primary-discard-n4-w14", "secondary-discard-n4-w28",
         "real-plugin-n4-w14"]
CASE_FILES = {
    "primary-discard-n4-w14": "phaseC_primary_matrix.jsonl",
    "secondary-discard-n4-w28": "phaseC_secondary_matrix.jsonl",
    "real-plugin-n4-w14": "phaseC_plugin_matrix.jsonl",
}
CASE_BYTES = {
    "primary-discard-n4-w14": 10737418240,
    "secondary-discard-n4-w28": 10737418240,
    "real-plugin-n4-w14": 2147483648,
}


def read_jsonl(path):
    p = Path(path)
    if not p.exists():
        return []
    with open(p) as fh:
        return [json.loads(line) for line in fh if line.strip()]


def vals(records, fn):
    return [fn(r) for r in records]


def stat_rec(records, fn):
    vs = [float(fn(r)) for r in records]
    if not vs:
        return None
    return {"n": len(vs), "median": statistics.median(vs),
            "min": min(vs), "max": max(vs), "values": vs}


def map_ms(r):
    if r.get("map_only_ns"):
        return r["map_only_ns"][0] / 1e6
    return r["g8_map_ns"][0] / 1e6


def join_ms(r):
    if r.get("join_ns"):
        return r["join_ns"][0] / 1e6
    return None


def round_stat(s, digits=3):
    if s is None:
        return None
    out = dict(s)
    for k in ("median", "min", "max"):
        out[k] = round(out[k], digits)
    out["values"] = [round(x, digits) for x in out["values"]]
    return out


# ---- matrix summaries ------------------------------------------------------
def build_matrix():
    out = {"phaseA": {}, "phaseC": {}}
    phase_a = read_jsonl(RESULTS / "phaseA_baseline_unprofiled.jsonl")
    for case in CASES:
        recs = [r for r in phase_a if r["case"] == case]
        if not recs:
            continue
        out["phaseA"][case] = summarize_arm(recs, case)
    for case in CASES:
        recs = read_jsonl(RESULTS / CASE_FILES[case])
        out["phaseC"][case] = {}
        for pol in POLICIES:
            for tel in (False, True):
                arm = [r for r in recs
                       if r["policy"] == pol and r["telemetry_enabled"] == tel]
                if not arm:
                    continue
                key = f"{pol}:{'on' if tel else 'off'}"
                out["phaseC"][case][key] = summarize_arm(arm, case)
    return out


def summarize_arm(recs, case):
    nbytes = CASE_BYTES[case]
    d = {
        "n": len(recs),
        "valid": all(r["valid"] for r in recs),
        "errors": [e for r in recs for e in r.get("errors", [])],
        "map_ms": round_stat(stat_rec(recs, map_ms), 2),
        "wall_s": round_stat(stat_rec(recs, lambda r: r["wall_s"]), 4),
        "join_ms": round_stat(stat_rec(
            [r for r in recs if join_ms(r) is not None], join_ms), 2),
        "throughput_MB_s": round_stat(stat_rec(
            recs, lambda r: nbytes / (map_ms(r) / 1e3) / 1e6), 1),
        "peak_ingress_MB": round_stat(stat_rec(
            recs, lambda r: r["monitor"]["peak_ingress_memfd_bytes"] / 1e6), 1),
        "peak_all_memfd_MB": round_stat(stat_rec(
            recs, lambda r: r["monitor"]["peak_all_memfd_bytes"] / 1e6), 1),
        "shmem_global_delta_peak_MB": round_stat(stat_rec(
            [r for r in recs
             if r["monitor"].get("shmem_global_delta_peak") is not None],
            lambda r: r["monitor"]["shmem_global_delta_peak"] / 1e6), 1),
        "peak_shmem_pmdmapped_MB": round_stat(stat_rec(
            recs, lambda r: r["monitor"]["peak_shmem_pmdmapped_bytes"] / 1e6), 1),
        "thp_delta": summarize_thp(recs),
    }
    tels = [r["telemetry"] for r in recs if r.get("telemetry")]
    if tels:
        fields = [
            "ack_packets", "malformed_packets", "punch_attempts",
            "punch_success", "punch_failures", "retry_attempts",
            "bytes_punched", "punch_min_len", "punch_max_len",
            "punch_mean_len", "punch_time_ns", "punch_max_ns",
            "max_gap_observed", "max_punch_gap", "max_gap_after_punch",
            "max_quantum_residual", "final_limit", "final_last_punched",
            "final_residual_tail", "exit_clean", "final_read_result",
        ]
        td = {}
        for f in fields:
            td[f] = round_stat(stat_rec(tels, lambda x: x[f]),
                               3 if "mean" in f else 0)
        td["quantum"] = tels[0]["quantum"]
        td["base_page_size"] = tels[0]["base_page_size"]
        attr = {}
        for f in fields:
            attr[f] = [t[f] for t in tels]
        d["telemetry"] = td
        d["telemetry_all"] = attr
    return d


THP_KEYS = [
    ("hugepages-2048kB", "shmem_alloc"),
    ("hugepages-2048kB", "shmem_fallback"),
    ("hugepages-2048kB", "split"),
    ("hugepages-1024kB", "shmem_alloc"),
    ("hugepages-1024kB", "shmem_fallback"),
    ("hugepages-1024kB", "split"),
    ("hugepages-512kB", "shmem_alloc"),
    ("hugepages-512kB", "split"),
]
VMSTAT_KEYS = ["thp_file_alloc", "thp_file_fallback", "thp_file_mapped",
               "thp_split_page", "thp_split_pmd", "thp_deferred_split_page"]


def summarize_thp(recs):
    out = {"mthp": {}, "vmstat": {}}
    for size, key in THP_KEYS:
        vs = [r["thp_delta"].get("mthp", {}).get(size, {}).get(key, 0)
              for r in recs]
        out["mthp"][f"{size}.{key}"] = round_stat(stat_rec(vs, lambda x: x), 1)
    for key in VMSTAT_KEYS:
        vs = [r["thp_delta"].get("vmstat", {}).get(key, 0) for r in recs]
        out["vmstat"][key] = round_stat(stat_rec(vs, lambda x: x), 1)
    return out


# ---- perf stat parsing -----------------------------------------------------
STAT_LINE = re.compile(
    r"^([0-9][0-9,]*(?:\.[0-9]+)?)\s+(?:(msec|usec|nsec|sec)\s+)?"
    r"([A-Za-z0-9_.-]+)\b(.*)$")
ELAPSED_LINE = re.compile(
    r"^\s*([0-9.]+)\s+\+-\s+([0-9.]+)\s+seconds time elapsed\s+(.*)$")


def parse_stat_file(path):
    p = Path(path)
    if not p.exists():
        return None
    events = {}
    elapsed = None
    for raw in p.read_text(errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith("Performance counter"):
            continue
        m = ELAPSED_LINE.match(line)
        if m:
            elapsed = {"value": float(m.group(1)),
                       "var_pct": float(m.group(2)),
                       "raw": line}
            continue
        main = line.split("#", 1)[0].strip()
        if not main:
            continue
        m = STAT_LINE.match(main)
        if not m:
            continue
        val = float(m.group(1).replace(",", ""))
        unit = m.group(2) or ""
        event = m.group(3)
        # variation + multiplexing percentages may sit on either side of '#'
        parens = re.findall(r"\(([^()]*)\)", line)
        var = None
        mux = None
        for g in parens:
            g = g.strip()
            mm = re.search(r"\+-\s*([0-9.]+)\s*%", g)
            if mm:
                var = float(mm.group(1))
                continue
            mm = re.fullmatch(r"([0-9.]+)\s*%", g)
            if mm:
                mux = float(mm.group(1))
        events[event] = {
            "value": val, "unit": unit, "var_pct": var,
            "multiplex_pct": mux,
        }
    return {"events": events, "elapsed": elapsed}


def build_stats():
    out = {}
    # Phase A
    for fn, label in [
        ("phaseA_baseline_stat_selected.jsonl", "phaseA_primary_selected"),
        ("phaseA_baseline_stat_d.jsonl", "phaseA_primary_d"),
        ("phaseA_baseline_real_stat_selected.jsonl", "phaseA_plugin_selected"),
    ]:
        recs = read_jsonl(RESULTS / fn)
        if not recs:
            continue
        r = recs[0]
        path = r.get("perf_stat_log")
        out[label] = {
            "policy": "baseline-unmodified",
            "case": r["case"],
            "source_head": r["source_head"],
            "map_ms": {
                "median": round(statistics.median(
                    x / 1e6 for x in (r.get("map_only_ns") or r["g8_map_ns"])), 2),
                "values": [round(x / 1e6, 2) for x in
                           (r.get("map_only_ns") or r["g8_map_ns"])],
            },
            "stat": parse_stat_file(path) if path else None,
            "log": path,
        }
    # Phase C
    for fn, tag in [
        ("phaseC_primary_stat_selected.jsonl", "primary_selected"),
        ("phaseC_primary_stat_d.jsonl", "primary_d"),
        ("phaseC_secondary_stat_selected.jsonl", "secondary_selected"),
        ("phaseC_plugin_stat_selected.jsonl", "plugin_selected"),
    ]:
        recs = read_jsonl(RESULTS / fn)
        for r in recs:
            key = f"{tag}:{r['policy']}"
            out[key] = {
                "policy": r["policy"],
                "case": r["case"],
                "source_head": r["source_head"],
                "map_ms": {
                    "median": round(statistics.median(
                        x / 1e6 for x in
                        (r.get("map_only_ns") or r["g8_map_ns"])), 2),
                    "values": [round(x / 1e6, 2) for x in
                               (r.get("map_only_ns") or r["g8_map_ns"])],
                },
                "stat": parse_stat_file(r.get("perf_stat_log")),
                "log": r.get("perf_stat_log"),
            }
    return out


# ---- perf.script profile analysis -----------------------------------------
def parse_perf_script(path):
    samples = []
    cur = None
    p = Path(path)
    if not p.exists():
        return samples
    with open(p, errors="replace") as fh:
        for line in fh:
            if not line.strip():
                continue
            if not line.startswith("\t"):
                if cur is not None:
                    samples.append(cur)
                cur = {"hdr": line.strip(), "frames": []}
            else:
                parts = line.strip().split(" ", 1)
                sym = parts[1].rsplit(" (", 1)[0] if len(parts) > 1 else parts[0]
                cur["frames"].append(sym)
    if cur is not None:
        samples.append(cur)
    return samples


def classify_profile(samples):
    tot = len(samples)
    d = collections.Counter()
    for s in samples:
        fr = s["frames"]
        leaf = fr[0] if fr else ""
        S = set(fr)
        is_fallow = ("ring_fallow_phys_main" in S or
                     "fr_py_fallow_phys" in S)
        is_pwrite = ("pwrite64" in S or "shmem_file_write_iter" in S)
        is_read = ("shmem_file_read_iter" in S or "copy_page_to_iter" in S)
        if leaf in ("rwsem_spin_on_owner", "osq_lock"):
            if is_fallow:
                d[f"{leaf}__fallow"] += 1
            elif is_pwrite:
                d[f"{leaf}__pwrite"] += 1
            else:
                d[f"{leaf}__other"] += 1
        if is_fallow:
            d["samples_fallow"] += 1
        if is_pwrite:
            d["samples_pwrite"] += 1
        if is_read:
            d["samples_read"] += 1
        if "shmem_fallocate" in S:
            d["samples_shmem_fallocate_inclusive"] += 1
        if "shmem_fallocate" in S and is_fallow:
            d["samples_shmem_fallocate_fallow"] += 1
        if leaf == "rwsem_spin_on_owner":
            d["leaf_rwsem_spin_on_owner"] += 1
        if leaf == "osq_lock":
            d["leaf_osq_lock"] += 1
    d["total_samples"] = tot
    keys = [
        "samples_fallow", "samples_pwrite", "samples_read",
        "samples_shmem_fallocate_inclusive", "samples_shmem_fallocate_fallow",
        "leaf_rwsem_spin_on_owner", "leaf_osq_lock",
        "rwsem_spin_on_owner__fallow", "rwsem_spin_on_owner__pwrite",
        "osq_lock__fallow", "osq_lock__pwrite",
    ]
    d["combined_rwsem_osq_fallow_pwrite"] = (
        d["rwsem_spin_on_owner__fallow"] + d["rwsem_spin_on_owner__pwrite"] +
        d["osq_lock__fallow"] + d["osq_lock__pwrite"])
    return {k: int(d.get(k, 0)) for k in keys + [
        "combined_rwsem_osq_fallow_pwrite"]} | {"total_samples": tot}


PROFILE_KEYS = [
    "total_samples", "samples_fallow", "samples_pwrite", "samples_read",
    "samples_shmem_fallocate_inclusive",
    "leaf_rwsem_spin_on_owner", "rwsem_spin_on_owner__fallow",
    "rwsem_spin_on_owner__pwrite", "leaf_osq_lock", "osq_lock__fallow",
    "osq_lock__pwrite", "combined_rwsem_osq_fallow_pwrite",
]


def build_profiles():
    sets = {}
    # Phase A unmodified baseline primary record: 3 reps
    pa = read_jsonl(RESULTS / "phaseA_baseline_record.jsonl")
    if pa:
        sets["phaseA_baseline_primary"] = (
            "baseline (unmodified)", "phaseA_baseline_primary",
            [ART / "perf" / "primary-discard-n4-w14" / "baseline" /
             f"rec-{r['index']}" / "perf.script" for r in pa])
    pc = read_jsonl(RESULTS / "phaseC_primary_record.jsonl")
    for pol in POLICIES:
        recs = [r for r in pc if r["policy"] == pol]
        if not recs:
            continue
        sets[f"phaseC_{pol}"] = (
            pol, "phaseC_primary",
            [ART / "phaseC" / "perf" / "primary-discard-n4-w14" / pol /
             f"rec-{r['index']}" / "perf.script" for r in recs])
    out = {}
    for key, (label, group, paths) in sets.items():
        reps = []
        for idx, path in enumerate(paths):
            c = classify_profile(parse_perf_script(path))
            c["rep"] = idx
            pct = {}
            tot = c["total_samples"] or 1
            for k in PROFILE_KEYS:
                if k != "total_samples":
                    pct[k + "_pct"] = round(c[k] / tot * 100, 2)
            c["pct"] = pct
            reps.append(c)
        agg = {}
        for k in PROFILE_KEYS:
            vs = [r[k] for r in reps]
            agg[k] = {"mean": round(statistics.mean(vs), 2),
                      "min": min(vs), "max": max(vs), "values": vs}
            if k != "total_samples":
                pvs = [r["pct"][k + "_pct"] for r in reps]
                agg[k + "_pct"] = {
                    "mean": round(statistics.mean(pvs), 2),
                    "min": min(pvs), "max": max(pvs),
                    "values": pvs}
        out[key] = {"label": label, "group": group, "reps": reps,
                    "aggregate": agg,
                    "paths": [str(x) for x in paths]}
    return out


# ---- telemetry overhead ----------------------------------------------------
def build_overhead():
    main = read_jsonl(RESULTS / "phaseC_primary_matrix.jsonl")
    over = read_jsonl(RESULTS / "phaseC_telemetry_overhead.jsonl")
    out = {}
    for label, recs in [("main_5rep", main), ("dedicated_8rep", over)]:
        out[label] = {}
        for pol in POLICIES:
            arm = {}
            for tel in (False, True):
                sub = [r for r in recs if r["policy"] == pol
                       and r["telemetry_enabled"] == tel]
                if sub:
                    arm["on" if tel else "off"] = round_stat(
                        stat_rec(sub, map_ms), 2)
            if "off" in arm and "on" in arm:
                offm = arm["off"]["median"]
                onm = arm["on"]["median"]
                arm["delta_ms"] = round(onm - offm, 2)
                arm["delta_pct"] = round((onm - offm) / offm * 100, 2)
            out[label][pol] = arm
    # perf record map-time overhead vs unprofiled primary telemetry-off
    rec = read_jsonl(RESULTS / "phaseC_primary_record.jsonl")
    out["record_overhead"] = {}
    for pol in POLICIES:
        sub = [r for r in rec if r["policy"] == pol]
        if not sub:
            continue
        un = [r for r in main if r["policy"] == pol
              and not r["telemetry_enabled"]]
        rm = statistics.median(map_ms(r) for r in sub)
        um = statistics.median(map_ms(r) for r in un)
        out["record_overhead"][pol] = {
            "record_map_ms": round(rm, 2),
            "unprofiled_map_ms": round(um, 2),
            "overhead_pct": round((rm - um) / um * 100, 2),
        }
    return out


# ---- markdown helpers ------------------------------------------------------
def fmt_stat(s, digits=2, unit=""):
    if not s:
        return "-"
    return (f"{s['median']:.{digits}f}{unit} "
            f"[{s['min']:.{digits}f}-{s['max']:.{digits}f}]")


def md_table(headers, rows):
    out = ["| " + " | ".join(headers) + " |",
           "|" + "|".join(["---"] * len(headers)) + "|"]
    for row in rows:
        out.append("| " + " | ".join(str(x) for x in row) + " |")
    return "\n".join(out)


def write_markdown(matrix, stats, profiles, overhead):
    lines = ["# Generated analysis tables", "",
             "Generated by `analyze_results.py` from `results/*.jsonl` and "
             "raw `perf.script` artifacts.", ""]
    lines += ["## 1. Unprofiled matrix (per arm; map = forkrun.map only)", ""]
    rows = []
    for case in CASES:
        for key, arm in matrix["phaseC"].get(case, {}).items():
            pol, tel = key.split(":")
            rows.append([
                case, pol, tel, arm["n"], arm["valid"],
                fmt_stat(arm["map_ms"]), fmt_stat(arm["throughput_MB_s"], 0),
                fmt_stat(arm["wall_s"], 3), fmt_stat(arm["join_ms"]),
                fmt_stat(arm["peak_ingress_MB"], 1),
            ])
    lines.append(md_table(
        ["case", "policy", "tel", "n", "valid", "map ms (med[range])",
         "MB/s (med[range])", "wall s", "join ms", "ingress peak MB"], rows))
    lines += ["", "### Phase A unmodified baseline", ""]
    rows = []
    for case, arm in matrix["phaseA"].items():
        rows.append([case, arm["n"], arm["valid"], fmt_stat(arm["map_ms"]),
                     fmt_stat(arm["throughput_MB_s"], 0),
                     fmt_stat(arm["wall_s"], 3), fmt_stat(arm["join_ms"]),
                     fmt_stat(arm["peak_ingress_MB"], 1)])
    lines.append(md_table(
        ["case", "n", "valid", "map ms", "MB/s", "wall s", "join ms",
         "ingress peak MB"], rows))
    lines += ["", "### Policy delta vs baseline (telemetry-off map ms; "
              "baseline = candidate unset quantum)", ""]
    rows = []
    for case in CASES:
        arms = matrix["phaseC"].get(case, {})
        if "baseline:off" not in arms:
            continue
        base = arms["baseline:off"]["map_ms"]["median"]
        for pol in POLICIES:
            arm = arms.get(f"{pol}:off")
            if not arm:
                continue
            m = arm["map_ms"]["median"]
            rows.append([case, pol, f"{base:.2f}", f"{m:.2f}",
                         f"{m - base:+.2f}",
                         f"{(m - base) / base * 100:+.2f}%"])
    if rows:
        lines.append(md_table(
            ["case", "policy", "baseline ms", "policy ms", "delta ms",
             "delta %"], rows))
    lines += ["", "## 2. Fallow telemetry (telemetry-on arms; median [range])",
              ""]
    rows = []
    for case in CASES:
        for pol in POLICIES:
            arm = matrix["phaseC"].get(case, {}).get(f"{pol}:on")
            if not arm or "telemetry" not in arm:
                continue
            t = arm["telemetry"]
            rows.append([
                case, pol, t["quantum"],
                fmt_stat(t["ack_packets"], 0),
                fmt_stat(t["punch_attempts"], 0),
                fmt_stat(t["punch_failures"], 0),
                fmt_stat(t["punch_min_len"], 0),
                fmt_stat(t["punch_max_len"], 0),
                fmt_stat(t["punch_mean_len"], 0),
                fmt_stat(t["punch_time_ns"], 0),
                fmt_stat(t["punch_max_ns"], 0),
                fmt_stat(t["max_gap_observed"], 0),
                fmt_stat(t["max_punch_gap"], 0),
                fmt_stat(t["max_gap_after_punch"], 0),
                fmt_stat(t["max_quantum_residual"], 0),
                fmt_stat(t["final_residual_tail"], 0),
                min(t["exit_clean"]["values"]),
            ])
    lines.append(md_table(
        ["case", "policy", "Q", "acks", "calls", "fails", "min_len",
         "max_len", "mean_len", "time_ns", "max_ns", "max_gap",
         "max_punch_gap", "max_post_gap", "max_Q_residual", "final_tail",
         "clean"], rows))
    lines += ["", "## 3. Memory / THP deltas (per arm; median values)", ""]
    for case in CASES:
        lines += [f"### {case}", ""]
        thp_rows = []
        arms = matrix["phaseC"].get(case, {})
        for pol in POLICIES:
            for tel in ("off", "on"):
                arm = arms.get(f"{pol}:{tel}")
                if not arm:
                    continue
                th = arm["thp_delta"]
                g = lambda sec, k: th[sec][k]["median"] if k in th[sec] else 0
                thp_rows.append([
                    pol, tel,
                    fmt_stat(arm["peak_ingress_MB"], 1),
                    fmt_stat(arm["shmem_global_delta_peak_MB"], 1),
                    fmt_stat(arm["peak_shmem_pmdmapped_MB"], 1),
                    f"{g('mthp', 'hugepages-2048kB.shmem_alloc'):.1f}",
                    f"{g('mthp', 'hugepages-2048kB.shmem_fallback'):.1f}",
                    f"{g('mthp', 'hugepages-2048kB.split'):.1f}",
                    f"{g('mthp', 'hugepages-1024kB.shmem_alloc'):.1f}",
                    f"{g('mthp', 'hugepages-1024kB.shmem_fallback'):.1f}",
                    f"{g('mthp', 'hugepages-1024kB.split'):.1f}",
                    f"{g('mthp', 'hugepages-512kB.split'):.1f}",
                    f"{g('vmstat', 'thp_split_page'):.1f}",
                ])
        lines.append(md_table(
            ["policy", "tel", "ingress peak MB", "Shmem delta peak MB",
             "PmdMapped peak MB", "2M alloc", "2M fallback", "2M split",
             "1M alloc", "1M fallback", "1M split", "512K split",
             "thp_split_page"], thp_rows))
        lines.append("")
    lines += ["## 4. Telemetry overhead (primary map ms)", ""]
    rows = []
    for pol in POLICIES:
        m = overhead["main_5rep"].get(pol, {})
        d = overhead["dedicated_8rep"].get(pol, {})
        rows.append([pol, fmt_stat(m.get("off")), fmt_stat(m.get("on")),
                     m.get("delta_ms"), m.get("delta_pct"),
                     fmt_stat(d.get("off")), fmt_stat(d.get("on")),
                     d.get("delta_ms"), d.get("delta_pct")])
    lines.append(md_table(
        ["policy", "main off", "main on", "delta ms", "delta %",
         "8rep off", "8rep on", "delta ms", "delta %"], rows))
    lines += ["", "### perf record map-time overhead vs unprofiled", ""]
    rows = [[p, v["unprofiled_map_ms"], v["record_map_ms"], v["overhead_pct"]]
            for p, v in overhead["record_overhead"].items()]
    lines.append(md_table(
        ["policy", "unprofiled ms", "record ms", "overhead %"], rows))
    lines += ["", "## 5. perf stat (mean of 5 runs per perf stat; ± and mux % "
              "as printed by perf)", ""]
    pa_group_keys = {
        "primary_selected": "phaseA_primary_selected",
        "primary_d": "phaseA_primary_d",
        "plugin_selected": "phaseA_plugin_selected",
    }
    for group in ("primary_selected", "primary_d", "secondary_selected",
                  "plugin_selected"):
        lines += [f"### {group}", ""]
        rows = []
        entries = []
        if group in pa_group_keys and pa_group_keys[group] in stats:
            entries.append(stats[pa_group_keys[group]])
        for pol in POLICIES:
            ent = stats.get(f"{group}:{pol}")
            if ent:
                entries.append(ent)
        for ent in entries:
            if not ent or not ent.get("stat"):
                continue
            ev = ent["stat"]["events"]
            el = ent["stat"]["elapsed"]
            cycles = ev.get("cycles", ev.get("cpu-cycles", {}))
            instr = ev.get("instructions", {})
            tc = ev.get("task-clock", {})
            cs = ev.get("context-switches", {})
            cm = ev.get("cache-misses", {})
            bm = ev.get("branch-misses", {})
            ipc = (instr.get("value", 0) / cycles.get("value")
                   if cycles.get("value") else 0)
            rows.append([
                ent["policy"] if ent["policy"] != "baseline-unmodified"
                else "baseline-PA",
                ent["map_ms"]["median"],
                f"{cycles.get('value', 0):.0f}",
                f"{instr.get('value', 0):.0f}", round(ipc, 2),
                f"{tc.get('value', 0):.1f}",
                f"{cs.get('value', 0):.0f}",
                f"{cm.get('value', 0):.0f}",
                f"{bm.get('value', 0):.0f}",
                el["value"] if el else None,
                cycles.get("multiplex_pct"),
                instr.get("multiplex_pct"),
            ])
        lines.append(md_table(
            ["policy", "map ms med", "cycles", "instructions", "IPC",
             "task-clock ms", "ctx-sw", "cache-misses", "branch-misses",
             "elapsed s", "cyc mux%", "ins mux%"], rows))
        lines.append("")
    lines += ["## 6. Perf profile symbol attribution (per-run samples)",
              ""]
    for key, p in profiles.items():
        lines += [f"### {key} ({p['label']})", ""]
        rows = []
        for rep in p["reps"]:
            rows.append([
                rep["rep"], rep["total_samples"],
                rep["samples_fallow"], rep["pct"].get("samples_fallow_pct"),
                rep["rwsem_spin_on_owner__fallow"],
                rep["pct"].get("rwsem_spin_on_owner__fallow_pct"),
                rep["rwsem_spin_on_owner__pwrite"],
                rep["pct"].get("rwsem_spin_on_owner__pwrite_pct"),
                rep["osq_lock__fallow"],
                rep["pct"].get("osq_lock__fallow_pct"),
                rep["osq_lock__pwrite"],
                rep["pct"].get("osq_lock__pwrite_pct"),
                rep["combined_rwsem_osq_fallow_pwrite"],
                rep["pct"].get("combined_rwsem_osq_fallow_pwrite_pct"),
                rep["samples_shmem_fallocate_inclusive"],
                rep["pct"].get("samples_shmem_fallocate_inclusive_pct"),
                rep["samples_pwrite"],
                rep["pct"].get("samples_pwrite_pct"),
                rep["samples_read"],
                rep["pct"].get("samples_read_pct"),
            ])
        lines.append(md_table(
            ["rep", "tot", "fallow", "fallow%", "rws_f", "rws_f%",
             "rws_p", "rws_p%", "osq_f", "osq_f%", "osq_p", "osq_p%",
             "rws+osq", "rws+osq%", "falloc_inc", "falloc_inc%",
             "pwrite_s", "pwrite_s%", "read_s", "read_s%"], rows))
        lines.append("")
    lines += ["### Profile aggregates (mean [min-max] over reps)", ""]
    arows = []
    for key, p in profiles.items():
        a = p["aggregate"]
        def fm(k, d=1):
            v = a[k]
            return f"{v['mean']:.{d}f} [{v['min']:.{d}f}-{v['max']:.{d}f}]"
        arows.append([
            key, fm("total_samples", 0), fm("samples_fallow", 1),
            fm("samples_fallow_pct", 2), fm("rwsem_spin_on_owner__fallow", 1),
            fm("rwsem_spin_on_owner__pwrite", 1),
            fm("osq_lock__fallow", 1), fm("osq_lock__pwrite", 1),
            fm("combined_rwsem_osq_fallow_pwrite", 1),
            fm("combined_rwsem_osq_fallow_pwrite_pct", 2),
            fm("samples_shmem_fallocate_inclusive", 1),
            fm("samples_shmem_fallocate_inclusive_pct", 2),
            fm("samples_pwrite_pct", 2), fm("samples_read_pct", 2),
        ])
    lines.append(md_table(
        ["profile", "total", "fallow", "fallow%", "rws_f", "rws_p",
         "osq_f", "osq_p", "rws+osq", "rws+osq%", "falloc_inc",
         "falloc_inc%", "pwrite%", "read%"], arows))
    lines.append("")
    return "\n".join(lines) + "\n"


def main():
    matrix = build_matrix()
    stats = build_stats()
    profiles = build_profiles()
    overhead = build_overhead()
    summary = {"matrix": matrix, "stats": stats, "overhead": overhead,
               "profiles": profiles}
    with open(HERE / "summary.json", "w") as fh:
        json.dump(summary, fh, indent=1, sort_keys=True)
        fh.write("\n")
    md = write_markdown(matrix, stats, profiles, overhead)
    (HERE / "analysis-tables.md").write_text(md)
    print(f"wrote {HERE/'summary.json'} ({os.path.getsize(HERE/'summary.json')} B)")
    print(f"wrote {HERE/'analysis-tables.md'}")


if __name__ == "__main__":
    main()
