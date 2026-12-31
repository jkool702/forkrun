#!/usr/bin/env python3
"""Process 8 MiB physical-Fallow baseline refresh measurements.

Reads results-refresh8m-{prod1,prod2,pipe}/runs.jsonl, compares to the
pre-refresh dry-run results, and writes:
  - refreshed rates JSON
  - delta tables (file + pipe)
  - refreshed results tables
  - summary JSON for the narrative report
Nothing in the repository is modified except the output paths passed in.
"""
import glob
import json
import os
import re
import statistics
import sys

G8 = ("/tmp/opencode/worktrees/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-"
      "IMPLEMENTATION-1/dev/supervisor/"
      "WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1")
OUTD = "/tmp/opencode/refresh8m"
OLD_RATES = os.path.join(OUTD, "fulldry_cell_rates.pre-refresh.json")
MANIFEST = os.path.join(G8, "BENCHMARK_MANIFEST_FULLDRY.json")


def load_rows(paths):
    rows = []
    for p in paths:
        if not os.path.exists(p):
            continue
        with open(p) as fh:
            for line in fh:
                line = line.strip()
                if not line:
                    continue
                try:
                    rows.append(json.loads(line))
                except Exception:
                    print(f"WARNING malformed line in {p}", file=sys.stderr)
    return rows


def summarize(rows, label):
    by = {}
    for r in rows:
        if r.get("warmup_or_measured") != "measured":
            continue
        by.setdefault(r["benchmark_id"], []).append(r)
    out = {}
    bad = {}
    for cid, rs in by.items():
        good = [r for r in rs if r.get("integrity_status") is True]
        failed = [r for r in rs if r.get("integrity_status") is not True]
        vals = sorted(r["bytes_per_second"] for r in good
                      if isinstance(r.get("bytes_per_second"), (int, float)))
        if failed:
            bad[cid] = len(failed)
        if not vals:
            continue
        out[cid] = {
            "label": label,
            "n": len(vals),
            "median": statistics.median(vals),
            "min": min(vals),
            "max": max(vals),
            "failed": len(failed),
        }
    return out, bad


def fmt_mbs(v):
    return f"{v / 1e6:.1f}"


def main():
    m = json.load(open(MANIFEST))
    byid = {c["benchmark_id"]: c for c in m["cells"]}
    old_rates = json.load(open(OLD_RATES))

    new_file_rows = load_rows([
        os.path.join(G8, "results-refresh8m-prod1/runs.jsonl"),
        os.path.join(G8, "results-refresh8m-prod2/runs.jsonl"),
    ])
    new_pipe_rows = load_rows([
        os.path.join(G8, "results-refresh8m-pipe/runs.jsonl"),
    ])
    old_files = sorted(
        p for p in glob.glob(os.path.join(G8, "results-fulldry-*/runs.jsonl"))
        if "pipe" not in p.split("/")[-2] and "refresh8m" not in p)
    old_pipe_files = sorted(
        p for p in glob.glob(os.path.join(G8, "results-fulldry-*/runs.jsonl"))
        if "pipe" in p.split("/")[-2])
    old_file_rows = load_rows(old_files)
    old_pipe_rows = load_rows(old_pipe_files)

    new_file, bad_nf = summarize(new_file_rows, "refresh-file")
    new_pipe, bad_np = summarize(new_pipe_rows, "refresh-pipe")
    old_file, bad_of = summarize(old_file_rows, "old-file")
    old_pipe, bad_op = summarize(old_pipe_rows, "old-pipe")

    print(f"new file cells={len(new_file)} bad={bad_nf}")
    print(f"new pipe cells={len(new_pipe)} bad={bad_np}")
    print(f"old file cells={len(old_file)} bad={len(bad_of)}")
    print(f"old pipe cells={len(old_pipe)} bad={len(bad_op)}")

    # Expected completeness for refreshed cells (measured rows == manifest reps)
    incomplete = []
    for src, rows in (("file", new_file), ("pipe", new_pipe)):
        for cid, st in rows.items():
            exp = byid[cid]["reps"]
            if st["n"] != exp:
                incomplete.append((src, cid, st["n"], exp))
    print("incomplete:", incomplete)

    # Phase-pipe IDs actually included in refresh pipe batch
    pipe_ids = set(new_pipe)
    print("pipe refreshed cells:", len(pipe_ids))

    # Build delta rows
    def delta_rows(new_map, old_map, old_label):
        out = []
        for cid in sorted(new_map):
            st = new_map[cid]
            c = byid.get(cid, {})
            orow = old_map.get(cid)
            old_v = orow["median"] if orow else None
            old_rate = old_rates["cells"].get(cid)
            # For cells whose old file-input rows were not preserved (e.g.
            # inputplace block-warm rows stored only under the old pipe
            # outdir), fall back to the old stored rate for the delta.
            old_ref = old_v if old_v is not None else old_rate
            d_pct_file = ((st["median"] - old_ref) / old_ref * 100
                          if old_ref else None)
            d_pct_rate = ((st["median"] - old_rate) / old_rate * 100
                          if old_rate else None)
            out.append({
                "benchmark_id": cid,
                "mode": c.get("mode"),
                "frontend": c.get("frontend"),
                "workload": c.get("workload"),
                "size_class": c.get("size_class"),
                "workers": c.get("workers"),
                "global_nodes": c.get("global_nodes"),
                "q_bytes": c.get("q_bytes"),
                "tags": c.get("tags", []),
                "placement": c.get("placement", "aware"),
                "new_mbs": st["median"] / 1e6,
                "new_min_mbs": st["min"] / 1e6,
                "new_max_mbs": st["max"] / 1e6,
                "new_n": st["n"],
                "old_file_mbs": old_v / 1e6 if old_v else None,
                "old_ref_mbs": old_ref / 1e6 if old_ref else None,
                "old_ref_is_rate": old_v is None and old_rate is not None,
                "old_rate_mbs": old_rate / 1e6 if old_rate else None,
                "delta_vs_old_file_pct": d_pct_file,
                "delta_vs_old_rate_pct": d_pct_rate,
            })
        return out

    file_delta = delta_rows(new_file, old_file, "old-file")
    pipe_delta = delta_rows(new_pipe, old_pipe, "old-pipe")

    # Update rates from new file cells
    new_rates = json.loads(json.dumps(old_rates))
    for cid, st in new_file.items():
        new_rates["cells"][cid] = float(st["median"])
    # Update fallback values where an exact old representative was refreshed.
    old_cells = old_rates["cells"]
    for k, v in list(new_rates["fallback"].items()):
        matches = [cid for cid, val in old_cells.items() if val == v]
        refreshed = [cid for cid in matches if cid in new_file]
        if len(matches) == 1 and refreshed:
            new_rates["fallback"][k] = float(new_file[refreshed[0]]["median"])
    new_rates["cells"] = dict(sorted(new_rates["cells"].items()))
    new_rates["fallback"] = dict(sorted(new_rates["fallback"].items()))
    new_rates["source"] = (
        "FULLDRY dev-host medians (i9-7940X, fake-NUMA4) 2026-12-26/27, "
        "with 2026-12-30 8 MiB physical-Fallow baseline refresh at "
        "f7256b25: all 169 measured multi-node production cells remeasured "
        "file-input (5 reps production / 3 reps sweeps, cooldown 1s, "
        "THP always); unaffected UMA/stage0/mlbench rows retained from "
        "FULLDRY; STREAM parallel payload 47.23 GB/s"
    )
    with open(os.path.join(OUTD, "fulldry_cell_rates.new.json"), "w") as f:
        json.dump(new_rates, f, indent=1)
        f.write("\n")

    # Result tables
    def table(rows, title):
        lines = [f"# {title}", "",
                 "Median bytes/s over integrity-OK measured reps. "
                 "MB/s = median(bytes_per_second)/1e6.", "",
                 "| Cell | Mode | W | Nodes | Q | med MB/s | min | max | reps | OK |",
                 "|---|---|---:|---|---|---:|---:|---:|---:|:--:|"]
        for r in sorted(rows, key=lambda x: x["benchmark_id"]):
            q = r["q_bytes"]
            qs = (f"{q // (1024*1024)}M" if q else "-")
            if q and q % (1024*1024):
                qs = f"{q // 1024}K"
            lines.append(
                f"| {r['benchmark_id']} | {r['mode']} | {r['workers']} | "
                f"{r['global_nodes']} | {qs} | {r['new_mbs']:.1f} | "
                f"{r['new_min_mbs']:.1f} | {r['new_max_mbs']:.1f} | "
                f"{r['new_n']} | OK |")
        return "\n".join(lines) + "\n"

    with open(os.path.join(OUTD, "REFRESH8M_RESULTS_TABLES.md"), "w") as f:
        f.write("# 8 MiB physical-Fallow refresh results "
                "(i9-7940X, fake-NUMA4, commit f7256b25)\n\n")
        f.write("Scope: 169 of 171 affected multi-node production cells "
                "(2 cold-cache block cells skipped: cache drop unavailable) "
                "plus 42-cell pipe-input subset. THP always; cooldown 1s; "
                "`FORKRUN_FALLOW_QUANTUM` unset (default 8 MiB).\n\n")
        f.write("## File input (production cells)\n\n")
        f.write("\n".join(table(file_delta, "File-input refresh").splitlines()[2:]))
        f.write("\n\n## Pipe input (`--pipe-input`)\n\n")
        f.write("\n".join(table(pipe_delta, "Pipe-input refresh").splitlines()[2:]))

    # Delta table
    def delta_table(rows):
        lines = ["| Cell | W | Nodes | Q | old ref MB/s | new MB/s | Δ% | n |",
                 "|---|---:|---|---|---:|---:|---:|---:|"]
        for r in sorted(rows, key=lambda x: x["benchmark_id"]):
            oldv = r["old_ref_mbs"]
            if oldv is None:
                olds = "-"; dp = "-"
            else:
                olds = f"{oldv:.1f}"
                dp = f"{r['delta_vs_old_file_pct']:+.2f}%"
            q = r["q_bytes"]
            qs = (f"{q // (1024*1024)}M" if q else "-")
            if q and q % (1024*1024):
                qs = f"{q // 1024}K"
            lines.append(
                f"| {r['benchmark_id']} | {r['workers']} | "
                f"{r['global_nodes']} | {qs} | {olds} | "
                f"{r['new_mbs']:.1f} | {dp} | {r['new_n']} |")
        return "\n".join(lines) + "\n"

    with open(os.path.join(OUTD, "REFRESH8M_DELTA.md"), "w") as f:
        f.write("# 8 MiB physical-Fallow refresh delta vs dry run\n\n")
        f.write("`old ref` is the old dry-run median over file-input reps "
                "(pre-refresh; old stored rate where file rows were not "
                "preserved). `Δ%` compares `new` to `old ref`.\n\n")
        f.write("## File input (production cells)\n\n")
        f.write(delta_table(file_delta))
        f.write("\n## Pipe input\n\n")
        f.write(delta_table(pipe_delta))

    # Summary stats
    def stats(rows, key="delta_vs_old_file_pct"):
        vals = [r[key] for r in rows if r[key] is not None]
        if not vals:
            return {}
        vals_s = sorted(vals)
        return {"n": len(vals), "median": statistics.median(vals_s),
                "mean": statistics.mean(vals_s),
                "p10": vals_s[int(0.1 * (len(vals_s)-1))],
                "p90": vals_s[int(0.9 * (len(vals_s)-1))],
                "min": min(vals_s), "max": max(vals_s)}

    # categories
    def category(r):
        tags = set(r["tags"])
        if "q-sweep" in tags:
            return "qsweep"
        if "worker-scaling" in tags:
            return "wscale"
        if "synthetic" in tags:
            return "synth"
        if "input-placement" in tags:
            return "inputplace"
        if "phase-medium" in tags:
            return "medium"
        if "cleanroom" in tags:
            return "cleanroom"
        if r["workload"].startswith("W"):
            if "discard" in tags or r["workload"] in ("W1",) and "prod" in r["benchmark_id"]:
                pass
            return "prod"
        return "plugin"

    # add coarse category using payload tags / id
    def coarse(r):
        cid = r["benchmark_id"]
        tags = set(r["tags"])
        if "q-sweep" in tags: return "qsweep"
        if "worker-scaling" in tags: return "wscale"
        if "synthetic" in tags: return "synth"
        if "input-placement" in tags: return "inputplace"
        if "cleanroom" in tags: return "cleanroom"
        if "discard" in tags or cid.startswith(("discard-", "inputplace-")): return "discard"
        if "plugin" in tags or cid.startswith(("plugin-", "cleanroom-")): return "plugin"
        if cid.startswith("prod-"): return "prod"
        if cid.startswith("qsweep-"): return "qsweep"
        if cid.startswith("wscale-") or cid.startswith("scale-"): return "wscale"
        if cid.startswith("synth-"): return "synth"
        return "other"

    def group_stats(rows, group_fn, delta_key="delta_vs_old_file_pct"):
        groups = {}
        for r in rows:
            if r[delta_key] is None:
                continue
            groups.setdefault(group_fn(r), []).append(r)
        out = {}
        for g, rs in sorted(groups.items()):
            out[g] = stats(rs, delta_key)
            out[g]["cells"] = len(rs)
        return out

    summary = {
        "new_file_cells": len(new_file),
        "new_pipe_cells": len(new_pipe),
        "incomplete": incomplete,
        "bad_new_file": bad_nf,
        "bad_new_pipe": bad_np,
        "file_by_mode": group_stats(file_delta, lambda r: r["mode"]),
        "file_by_frontend": group_stats(file_delta, lambda r: r["frontend"]),
        "file_by_coarse": group_stats(file_delta, lambda r: coarse(r)),
        "pipe_by_mode": group_stats(pipe_delta, lambda r: r["mode"]),
        "pipe_by_coarse": group_stats(pipe_delta, lambda r: coarse(r)),
        "n4w28_file": [
            r for r in file_delta
            if r["global_nodes"] == 4 and r["workers"] == 28
        ],
        "n4w28_pipe": [
            r for r in pipe_delta
            if r["global_nodes"] == 4 and r["workers"] == 28
        ],
        "file_missing_old": [r["benchmark_id"] for r in file_delta
                             if r["old_file_mbs"] is None],
        "file_missing_old_ref": [r["benchmark_id"] for r in file_delta
                                if r["old_ref_mbs"] is None],
    }
    with open(os.path.join(OUTD, "refresh8m_summary.json"), "w") as f:
        json.dump(summary, f, indent=1)
    print("wrote outputs")
    print(json.dumps({k: summary[k] for k in
                      ("new_file_cells", "new_pipe_cells", "incomplete",
                       "bad_new_file", "bad_new_pipe", "file_by_mode",
                       "file_by_coarse", "pipe_by_mode")}, indent=1))


if __name__ == "__main__":
    main()
