#!/usr/bin/env python3
"""Reusable native-perf profiling harness for the WO-NATIVE-PERF-PROFILING cases.

Reuses the canonical G8 benchmark manifest cell definitions and the G8 driver
template / plugin builder (run_g8_benchmarks.py) unchanged.  Supports:
  - unprofiled correctness + timing runs (repeatable baseline)
  - perf stat (detailed default + compact selected-event set)
  - perf record (cycles, DWARF call graphs, inherited descendants)
  - conversion of perf.data -> perf.script -> stacks.folded -> SVG flamegraph
  - perf report --stdio top-symbol summaries
  - a serial all-cases campaign

Raw profiler artifacts live under a persistent --artifacts-root (default
$HOME/forkrun-perf-artifacts/<commit12>/<case>/); transient benchmark output
files are placed under a scratch directory and removed after hashing.
"""
import argparse
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
FLAMEGRAPH_DIR = Path("/mnt/ramdisk/FlameGraph")
STACKCOLLAPSE = FLAMEGRAPH_DIR / "stackcollapse-perf.pl"
FLAMEGRAPH = FLAMEGRAPH_DIR / "flamegraph.pl"
PERF = shutil.which("perf") or "perf"

try:
    import xxhash as _xxhash
except Exception:  # noqa: BLE001
    _xxhash = None

_TIMEOUT_S = 900
_G8 = None


def _load_g8(cases_spec):
    global _G8
    if _G8 is not None:
        return _G8
    g8_runner = REPO / cases_spec["g8_dir"] / "run_g8_benchmarks.py"
    spec = importlib.util.spec_from_file_location("_g8_runner", str(g8_runner))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    _G8 = mod
    return mod


def sha256_path(path):
    h = __import__("hashlib").sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def hash_file(path):
    if _xxhash is not None:
        h = _xxhash.xxh3_128()
        with open(path, "rb") as fh:
            for chunk in iter(lambda: fh.read(1 << 22), b""):
                h.update(chunk)
        return h.hexdigest()
    return sha256_path(path)


def read_json(path):
    with open(path) as fh:
        return json.load(fh)


def load_spec():
    return read_json(HERE / "cases.json")


def load_case(spec, name):
    matches = [c for c in spec["cases"] if c["name"] == name]
    if len(matches) != 1:
        raise SystemExit(f"case {name!r} not found/unique in cases.json")
    c = dict(matches[0])
    manifest = read_json(REPO / c["manifest"])
    cells = {x["benchmark_id"]: x for x in manifest["cells"]}
    if c["benchmark_id"] not in cells:
        raise SystemExit(
            f"case {name}: benchmark_id {c['benchmark_id']} not in {c['manifest']}")
    c["_cell"] = cells[c["benchmark_id"]]
    c["_manifest"] = manifest
    fix_dir = Path(spec.get("fixture_dir", "/dev/shm/g8-bench-inputs"))
    c["_fixture_path"] = fix_dir / c["fixture"]
    if not c["_fixture_path"].is_file():
        raise SystemExit(f"case {name}: fixture missing: {c['_fixture_path']}")
    size = c["_fixture_path"].stat().st_size
    if size != c["_cell"]["input_bytes"]:
        raise SystemExit(
            f"case {name}: fixture size {size} != cell input_bytes "
            f"{c['_cell']['input_bytes']}")
    return c


def fixture_digest(case, cache):
    p = case["_fixture_path"]
    key = str(p)
    if key not in cache:
        cache[key] = hash_file(p)
    return cache[key]


def validate_run(case, out_path, report_path, rc, stdout, expected_map_lines):
    errors = []
    if rc != 0:
        errors.append(f"rc={rc}")
    if not os.path.exists(report_path):
        errors.append("missing DPL report")
        rep = {}
    else:
        try:
            rep = read_json(report_path)
        except Exception as e:  # noqa: BLE001
            errors.append(f"bad DPL report: {e}")
            rep = {}
    exp = case["expected"]
    for k, v in exp.get("report", {}).items():
        got = rep.get(k)
        if got != v:
            errors.append(f"report.{k}={got!r} expected {v!r}")
    for k, v in exp.get("report_min", {}).items():
        got = rep.get(k)
        if not isinstance(got, int) or got < v:
            errors.append(f"report.{k}={got!r} expected >= {v}")
    out_bytes = os.path.getsize(out_path) if os.path.exists(out_path) else None
    out_hash = None
    if out_bytes is not None:
        out_hash = hash_file(out_path)
        if out_bytes != exp["output_bytes"]:
            errors.append(f"output_bytes={out_bytes} expected {exp['output_bytes']}")
        if out_hash != exp["output_xxh3_128"]:
            errors.append(
                f"output_hash={out_hash} expected {exp['output_xxh3_128']}")
    map_ns = [int(x) for x in re.findall(r"G8_MAP_NS=(\d+)", stdout or "")]
    if len(map_ns) != expected_map_lines:
        errors.append(
            f"G8_MAP_NS lines={len(map_ns)} expected {expected_map_lines}")
    return {
        "valid": not errors,
        "errors": errors,
        "output_bytes": out_bytes,
        "output_hash": out_hash,
        "map_ns": map_ns,
        "report": rep,
    }


def _prepare_driver(case, artifact_dir, scratch_dir, spec):
    g8 = _load_g8(spec)
    artifact_dir = Path(artifact_dir)
    scratch_dir = Path(scratch_dir)
    drivers = artifact_dir / "drivers"
    drivers.mkdir(parents=True, exist_ok=True)
    scratch_dir.mkdir(parents=True, exist_ok=True)
    plugins = {}
    if case["_cell"].get("payload_kind") in ("plugin", "plugin_cleanroom"):
        plugins = g8.build_plugins([case["_cell"]], str(artifact_dir))
    out_path = scratch_dir / "out.bin"
    report_path = scratch_dir / "report.json"
    pidf = scratch_dir / "ingest.pid"
    for p in (out_path, report_path, pidf):
        try:
            p.unlink()
        except OSError:
            pass
    argv, env = g8.py_command(
        case["_cell"], str(case["_fixture_path"]), str(out_path), str(pidf),
        str(drivers), plugins, str(report_path),
        pipe_input=bool(case["pipe_input"]))
    env = dict(env)
    tmp = scratch_dir / "tmp"
    tmp.mkdir(exist_ok=True)
    env["TMPDIR"] = str(tmp)
    for k in ("FORKRUN_CLEANROOM", "FORKRUN_CLEANROOM_NUMA",
              "FORKRUN_NUMA_BLIND", "FORKRUN_NUMA_INGEST_ZC",
              "FORKRUN_NUMA_INGEST", "FORKRUN_NUMA_INGEST_NODES",
              "FORKRUN_NUMA_INGEST_CLAIM", "FORKRUN_NUMA_INGEST_REPORT",
              "LD_PRELOAD"):
        env.pop(k, None)
    # Remove explicit user DPL env that the canonical driver would otherwise
    # inherit; G8 sets only FORKRUN_NUMA_INGEST_REPORT for dpl cells.
    env["FORKRUN_NUMA_INGEST_REPORT"] = str(report_path)
    return argv, env, str(out_path), str(report_path), plugins


def _run_one(case, spec, artifact_dir, scratch_root, mode, *, index,
             prefix_argv=None, perf_out=None, expected_map_lines=1,
             freq=None, event=None, call_graph=None):
    artifact_dir = Path(artifact_dir)
    scratch_root = Path(scratch_root)
    scratch_root.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(
        prefix=f"{case['name']}-{mode}-r{index}-", dir=str(scratch_root)))
    argv, env, out_path, report_path, plugins = _prepare_driver(
        case, artifact_dir, scratch, spec)
    cmd = list(prefix_argv or []) + argv
    if mode == "record" and perf_out:
        # perf record options must precede the command after "--"
        cmd = [PERF, "record", "-F", str(freq), "-e", event,
               "--call-graph", call_graph, "--inherit",
               "-o", str(perf_out), "--"] + argv
    stdout_path = artifact_dir / "logs" / f"{mode}-r{index}.stdout"
    stderr_path = artifact_dir / "logs" / f"{mode}-r{index}.stderr"
    stdout_path.parent.mkdir(parents=True, exist_ok=True)
    t0 = time.monotonic()
    try:
        proc = subprocess.run(cmd, cwd=str(REPO), env=env,
                              capture_output=True, text=True,
                              timeout=_TIMEOUT_S)
        rc = proc.returncode
        stdout, stderr = proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as e:
        rc = -999
        stdout = (e.stdout or b"").decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        stderr = (e.stderr or b"").decode(errors="replace") if isinstance(e.stderr, bytes) else (e.stderr or "")
    wall = time.monotonic() - t0
    stdout_path.write_text(stdout)
    stderr_path.write_text(stderr)
    val = validate_run(case, out_path, report_path, rc, stdout,
                       expected_map_lines)
    # Keep small report copy; remove large output file (digest retained).
    try:
        if os.path.exists(report_path):
            shutil.copy(report_path, artifact_dir / "logs" / f"{mode}-r{index}.report.json")
    except OSError:
        pass
    try:
        if os.path.exists(out_path):
            os.unlink(out_path)
    except OSError:
        pass
    rec = {
        "case": case["name"],
        "benchmark_id": case["benchmark_id"],
        "mode": mode,
        "index": index,
        "command": cmd,
        "env_subset": {k: env.get(k) for k in (
            "TMPDIR", "FORKRUN_NUMA_INGEST_REPORT",
            "FORKRUN_TEST_INGEST_PIDFILE") if k in env},
        "wall_s": round(wall, 6),
        "rc": rc,
        "pipe_input": bool(case["pipe_input"]),
        "perf_data": str(perf_out) if perf_out else None,
        "freq": freq,
        "event": event,
        "call_graph": call_graph,
        "stdout_log": str(stdout_path),
        "stderr_log": str(stderr_path),
        **val,
    }
    shutil.rmtree(scratch, ignore_errors=True)
    return rec


def action_unprofiled(case, spec, artifacts_root, reps, scratch_root):
    adir = Path(artifacts_root) / case["name"]
    adir.mkdir(parents=True, exist_ok=True)
    recs = []
    for r in range(reps):
        rec = _run_one(case, spec, adir, scratch_root, "unprofiled", index=r)
        recs.append(rec)
        print(f"[unprofiled] {case['name']} r{r} ok={rec['valid']} "
              f"wall={rec['wall_s']:.3f}s map_ms="
              f"{[round(x/1e6, 1) for x in rec['map_ns']]} "
              f"{rec['errors']}", flush=True)
    with open(adir / "unprofiled.jsonl", "a") as fh:
        for rec in recs:
            fh.write(json.dumps(rec) + "\n")
    return recs


def action_stat(case, spec, artifacts_root, repeat, scratch_root,
                event_set=None, tag="d"):
    adir = Path(artifacts_root) / case["name"]
    adir.mkdir(parents=True, exist_ok=True)
    if event_set is None:
        prefix = [PERF, "stat", "-d", "-r", str(repeat), "--"]
        log_name = "perf-stat-d.log"
    else:
        prefix = [PERF, "stat", "-r", str(repeat), "-e", event_set, "--"]
        log_name = "perf-stat-selected.log"
    rec = _run_one(case, spec, adir, scratch_root, f"stat-{tag}", index=0,
                   prefix_argv=prefix, expected_map_lines=repeat)
    log = Path(rec["stderr_log"])
    if log.exists():
        shutil.copy(log, adir / log_name)
    rec["perf_stat_log"] = str(adir / log_name)
    with open(adir / f"stat-{tag}.json", "w") as fh:
        json.dump(rec, fh, indent=2)
    print(f"[stat-{tag}] {case['name']} ok={rec['valid']} "
          f"wall={rec['wall_s']:.2f}s map_ms="
          f"{[round(x/1e6, 1) for x in rec['map_ns']]} {rec['errors']}",
          flush=True)
    return rec


def action_fold(case, perfdata, artifact_dir, svg_path, title=None):
    artifact_dir = Path(artifact_dir)
    artifact_dir.mkdir(parents=True, exist_ok=True)
    svg_path = Path(svg_path)
    svg_path.parent.mkdir(parents=True, exist_ok=True)
    script = artifact_dir / "perf.script"
    folded = artifact_dir / "stacks.folded"
    title = title or f"{case['name']} — native CPU samples"
    # perf script with an explicit field list (no sample period/trace):
    # stackcollapse-perf.pl then weights each sample as 1, so the flamegraph
    # basis is sample counts as required, not sampled cycle periods.  The
    # `trace` field is omitted because this perf rejects it for hardware
    # events; the remaining fields are the standard stack-collapse shape.
    p = subprocess.run(
        [PERF, "script", "-i", str(perfdata),
         "-F", "comm,pid,tid,time,event,ip,sym,dso"],
        capture_output=True, text=True, timeout=600)
    (artifact_dir / "perf-script.stderr").write_text(p.stderr)
    if p.returncode != 0:
        raise SystemExit(f"perf script failed rc={p.returncode}: {p.stderr[-1000:]}")
    script.write_text(p.stdout)
    # stackcollapse
    with open(script, "rb") as i, open(folded, "wb") as o:
        p2 = subprocess.run([str(STACKCOLLAPSE)], stdin=i, stdout=o,
                            stderr=subprocess.PIPE, timeout=600)
    (artifact_dir / "stackcollapse.stderr").write_bytes(p2.stderr)
    if p2.returncode != 0:
        raise SystemExit(f"stackcollapse failed rc={p2.returncode}: "
                         f"{p2.stderr.decode(errors='replace')[-1000:]}")
    # flamegraph
    with open(folded, "rb") as i, open(svg_path, "wb") as o:
        p3 = subprocess.run(
            [str(FLAMEGRAPH), "--title", title, "--countname", "samples"],
            stdin=i, stdout=o, stderr=subprocess.PIPE, timeout=600)
    (artifact_dir / "flamegraph.stderr").write_bytes(p3.stderr)
    if p3.returncode != 0:
        raise SystemExit(f"flamegraph failed rc={p3.returncode}: "
                         f"{p3.stderr.decode(errors='replace')[-1000:]}")
    print(f"[fold] {case['name']} perf.script={script} "
          f"folded={folded} svg={svg_path} "
          f"folded_bytes={folded.stat().st_size} svg_bytes={svg_path.stat().st_size}",
          flush=True)
    return {"perf_script": str(script), "stacks_folded": str(folded),
            "svg": str(svg_path), "title": title}


def action_report(case, perfdata, artifact_dir, out_dir):
    artifact_dir = Path(artifact_dir)
    artifact_dir.mkdir(parents=True, exist_ok=True)
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    # perf 7.3.8 lacks a 'tid' sort key; use comm,pid,dso,symbol.
    common = [PERF, "report", "-i", str(perfdata), "--stdio",
              "--sort", "comm,pid,dso,symbol"]
    inc = common + ["--percent-limit", "0.5"]
    selfrep = common + ["--no-children", "--percent-limit", "0.5"]
    p1 = subprocess.run(inc, capture_output=True, text=True, timeout=600)
    p2 = subprocess.run(selfrep, capture_output=True, text=True, timeout=600)
    (artifact_dir / "perf-report-inclusive.stderr").write_text(p1.stderr)
    (artifact_dir / "perf-report-self.stderr").write_text(p2.stderr)
    (artifact_dir / "perf-report-inclusive.txt").write_text(p1.stdout)
    (artifact_dir / "perf-report-self.txt").write_text(p2.stdout)
    for name, data in (("inclusive", p1.stdout), ("self", p2.stdout)):
        (out_dir / f"{case['name']}.{name}.txt").write_text(data)
    if p1.returncode != 0 or p2.returncode != 0:
        raise SystemExit(f"perf report failed: {p1.returncode}/{p2.returncode}")
    print(f"[report] {case['name']} inclusive={len(p1.stdout)}B "
          f"self={len(p2.stdout)}B -> {out_dir}", flush=True)
    return {"inclusive": str(out_dir / f"{case['name']}.inclusive.txt"),
            "self": str(out_dir / f"{case['name']}.self.txt")}


def action_record(case, spec, artifacts_root, scratch_root, svgs_dir,
                  reports_dir, freq, event, call_graph, title=None):
    adir = Path(artifacts_root) / case["name"]
    adir.mkdir(parents=True, exist_ok=True)
    perfdata = adir / "perf.data"
    try:
        perfdata.unlink()
    except OSError:
        pass
    rec = _run_one(case, spec, adir, scratch_root, "record", index=0,
                   perf_out=perfdata, expected_map_lines=1,
                   freq=freq, event=event, call_graph=call_graph)
    rec["perf_stat_log"] = None
    with open(adir / "record.json", "w") as fh:
        json.dump(rec, fh, indent=2)
    print(f"[record] {case['name']} ok={rec['valid']} "
          f"wall={rec['wall_s']:.2f}s map_ms="
          f"{[round(x/1e6, 1) for x in rec['map_ns']]} "
          f"perf.data={perfdata.stat().st_size if perfdata.exists() else None}B "
          f"{rec['errors']}", flush=True)
    if not rec["valid"]:
        return rec
    svg = Path(svgs_dir) / f"{case['name']}.cpu.svg"
    fold_info = action_fold(case, perfdata, adir, svg, title=title)
    rep_info = action_report(case, perfdata, adir, reports_dir)
    rec.update({"fold": fold_info, "perf_report": rep_info})
    with open(adir / "record.json", "w") as fh:
        json.dump(rec, fh, indent=2)
    return rec


def metadata(spec, artifacts_root):
    g8 = _load_g8(spec)
    so = REPO / "python" / "forkrun" / "libforkrun_python.so"
    return {
        "schema": "wo-native-perf-campaign/1",
        "baseline_commit": spec["baseline_commit"],
        "current_head": subprocess.check_output(
            ["git", "-C", str(REPO), "rev-parse", "HEAD"]).decode().strip(),
        "branch": subprocess.check_output(
            ["git", "-C", str(REPO), "branch", "--show-current"]).decode().strip(),
        "perf_version": subprocess.check_output(
            [PERF, "--version"], text=True).strip(),
        "flamegraph_head": subprocess.check_output(
            ["git", "-C", str(FLAMEGRAPH_DIR), "rev-parse", "HEAD"]).decode().strip(),
        "flamegraph_dir": str(FLAMEGRAPH_DIR),
        "profiling_substrate": str(so),
        "profiling_substrate_sha256": sha256_path(so) if so.exists() else None,
        "g8_runner_repo": g8.REPO,
        "python": sys.version,
        "kernel": subprocess.check_output(["uname", "-r"], text=True).strip(),
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cases-file", default=str(HERE / "cases.json"))
    sub = ap.add_subparsers(dest="action", required=True)

    p_list = sub.add_parser("list")

    def add_common(p):
        p.add_argument("--case", default=None)
        p.add_argument("--artifacts-root",
                       default=str(Path.home() / "forkrun-perf-artifacts" /
                                   "04c912de"))
        p.add_argument("--scratch-root", default="/tmp/opencode/perf-scratch")

    p_u = sub.add_parser("unprofiled"); add_common(p_u)
    p_u.add_argument("--reps", type=int, default=3)

    p_s = sub.add_parser("stat"); add_common(p_s)
    p_s.add_argument("--repeat", type=int, default=5)
    p_s.add_argument("--events", default=None,
                     help="optional explicit event list (runs selected set)")

    p_r = sub.add_parser("record"); add_common(p_r)
    p_r.add_argument("--svgs-dir", default=str(HERE / "flamegraphs"))
    p_r.add_argument("--reports-dir", default=str(HERE / "perf-reports"))
    p_r.add_argument("--freq", type=int, default=99)
    p_r.add_argument("--event", default="cycles")
    p_r.add_argument("--call-graph", default="dwarf,16384")
    p_r.add_argument("--title", default=None)

    p_f = sub.add_parser("fold")
    p_f.add_argument("--case", required=True)
    p_f.add_argument("--perfdata", required=True)
    p_f.add_argument("--artifact-dir", required=True)
    p_f.add_argument("--svg", required=True)
    p_f.add_argument("--title", default=None)

    p_rep = sub.add_parser("report")
    p_rep.add_argument("--case", required=True)
    p_rep.add_argument("--perfdata", required=True)
    p_rep.add_argument("--artifact-dir", required=True)
    p_rep.add_argument("--out-dir", default=str(HERE / "perf-reports"))

    p_all = sub.add_parser("all"); add_common(p_all)
    p_all.add_argument("--svgs-dir", default=str(HERE / "flamegraphs"))
    p_all.add_argument("--reports-dir", default=str(HERE / "perf-reports"))
    p_all.add_argument("--reps", type=int, default=3)
    p_all.add_argument("--stat-repeat", type=int, default=5)
    p_all.add_argument("--freq", type=int, default=99)
    p_all.add_argument("--event", default="cycles")
    p_all.add_argument("--call-graph", default="dwarf,16384")
    p_all.add_argument("--selected-events",
                       default="cycles,instructions,branches,branch-misses,"
                               "cache-references,cache-misses,task-clock,"
                               "context-switches,cpu-migrations,page-faults")

    args = ap.parse_args()
    spec = load_spec()
    if args.action == "list":
        for c in spec["cases"]:
            cc = load_case(spec, c["name"])
            print(f"{cc['name']}: {cc['phase']}")
            print(f"  cell={cc['benchmark_id']} manifest={cc['manifest']}")
            print(f"  fixture={cc['_fixture_path']} pipe_input={cc['pipe_input']} "
                  f"input_bytes={cc['_cell']['input_bytes']}")
        return 0

    if args.action in ("fold", "report"):
        case = load_case(spec, args.case)
        if args.action == "fold":
            action_fold(case, args.perfdata, args.artifact_dir, args.svg,
                        title=args.title)
        else:
            action_report(case, args.perfdata, args.artifact_dir, args.out_dir)
        return 0

    names = [args.case] if args.case else [c["name"] for c in spec["cases"]]
    cases = [load_case(spec, n) for n in names]
    cache = {}
    for c in cases:
        h = fixture_digest(c, cache)
        if h != c["fixture_xxh3_128"]:
            raise SystemExit(f"fixture hash drift for {c['name']}: {h}")
    meta = metadata(spec, args.artifacts_root)

    if args.action == "unprofiled":
        for c in cases:
            action_unprofiled(c, spec, args.artifacts_root, args.reps,
                              args.scratch_root)
    elif args.action == "stat":
        for c in cases:
            action_stat(c, spec, args.artifacts_root, args.repeat,
                        args.scratch_root, event_set=None, tag="d")
            if args.events:
                action_stat(c, spec, args.artifacts_root, args.repeat,
                            args.scratch_root, event_set=args.events,
                            tag="selected")
    elif args.action == "record":
        for c in cases:
            action_record(c, spec, args.artifacts_root, args.scratch_root,
                          args.svgs_dir, args.reports_dir, args.freq,
                          args.event, args.call_graph, title=None)
    elif args.action == "all":
        all_recs = []
        for c in cases:
            us = action_unprofiled(c, spec, args.artifacts_root, args.reps,
                                   args.scratch_root)
            sd = action_stat(c, spec, args.artifacts_root, args.stat_repeat,
                             args.scratch_root, event_set=None, tag="d")
            ss = action_stat(c, spec, args.artifacts_root, args.stat_repeat,
                             args.scratch_root,
                             event_set=args.selected_events, tag="selected")
            rec = action_record(c, spec, args.artifacts_root,
                                args.scratch_root, args.svgs_dir,
                                args.reports_dir, args.freq, args.event,
                                args.call_graph, title=None)
            all_recs.append({"case": c["name"], "unprofiled": us,
                             "stat_d": sd, "stat_selected": ss,
                             "record": rec})
        out = Path(args.artifacts_root) / "campaign-results.json"
        out.parent.mkdir(parents=True, exist_ok=True)
        meta["results"] = all_recs
        with open(out, "w") as fh:
            json.dump(meta, fh, indent=2)
        print(f"[campaign] wrote {out}", flush=True)
        if any(not r.get("valid") for entry in all_recs
               for r in (entry["unprofiled"] + [entry["stat_d"],
                                                 entry["stat_selected"],
                                                 entry["record"]])):
            print("[campaign] WARNING: invalid run(s) present", flush=True)
            return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
