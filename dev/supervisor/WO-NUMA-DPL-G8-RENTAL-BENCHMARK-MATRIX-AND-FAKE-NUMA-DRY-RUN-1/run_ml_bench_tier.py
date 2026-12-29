#!/usr/bin/env python3
"""Track 4 thin wrapper around the HISTORICAL ML benchmark.

The historical benchmark is python/benchmarks/ml/bench_ml_pipeline.py
(+ bench_harness.time_it, ml_data_gen corpus, ml/plugins/*.c).  It is
executed VERBATIM -- this wrapper never rewrites its timing code,
workload, warmup (time_it warmup=1), or output semantics:

- aware cell: the bench's own CLI in its --isolate child form
  (pregen subprocess, then --only-system forkrun-plugin), exactly as
  run_isolated() invokes it, restricted to the forkrun-plugin system.
  Primary metric = the bench's own in-process map() median timing
  (CSV lines_per_s), i.e. the historical measurement boundary.
- dpl cell (ADAPTED comparison, labeled as such): the identical CLI
  invocation, but forkrun.map is wrapped to inject nodes='@4',
  dpl=True, dpl_q='2097152'.  The bench logic, timing, corpus, and
  plugins are untouched; only the frontend call gains DPL kwargs --
  the bench offers no native DPL selection to preserve.

The wrapper's own wall time is reported separately (wrapper_wall_s)
and never replaces the bench's in-process timing.  Bench stdout is
forwarded to stderr; stdout carries one MLTIER_JSON line for the
G8 runner: per-variant rows (records/s verbatim from CSV plus
derived MB/s input), corpus identities (xxh3_128), and sha256 of every
historical source file executed (source provenance stays sha256).
"""
import argparse
import csv
import hashlib
import json
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import resource_guard as _rg  # noqa: E402
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
BENCH = os.path.join(REPO, "python", "benchmarks", "ml",
                     "bench_ml_pipeline.py")
SOURCES = [
    "python/benchmarks/ml/bench_ml_pipeline.py",
    "python/benchmarks/bench_harness.py",
    "python/benchmarks/ml/ml_data_gen.py",
    "python/benchmarks/ml/ml_payload.py",
    "python/benchmarks/ml/plugins/ml_plugin_light.c",
    "python/benchmarks/ml/plugins/ml_plugin_medium.c",
    "python/benchmarks/ml/plugins/ml_plugin_heavy.c",
    "python/benchmarks/ml/plugins/ml_plugin_yyjson.c",
    "python/benchmarks/ml/plugins/yyjson.c",
    "python/benchmarks/ml/plugins/yyjson.h",
]


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _input_hash(path):
    """Corpus identity: xxh3_128 (change detection on locally generated
    corpora; FULLDRY 2026-12-26 — sha256 here cost ~0.5 GB/s over
    GiB-scale corpora per row). Falls back to sha256 if py-xxhash is
    absent; the alg is recorded in the payload."""
    try:
        import xxhash
        h = xxhash.xxh3_128()
        alg = "xxh3_128"
    except Exception:
        h = hashlib.sha256()
        alg = "sha256"
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest(), alg


_CORPUS_MARKER = ".ml_corpus_manifest.json"


def _line_count(path):
    n = 0
    last = b""
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            n += chunk.count(b"\n")
            last = chunk[-1:]
    if last and last != b"\n":
        n += 1
    return n


def _validate_or_repair_corpora(tmpdir, variants, records):
    """Ensure requested ML corpora are complete before the bench runs.

    Returns (rc, error_message_or_None, needed_regeneration). An
    interrupted generate_data() leaves a truncated ml_*.jsonl with no
    marker; size/line-count validation detects it and regenerates
    instead of silently benchmarking a short corpus. Marker writes are
    atomic (tmp + fsync + os.replace).
    """
    marker_path = os.path.join(tmpdir, _CORPUS_MARKER)
    marker = {"version": 1, "variants": {}}
    try:
        loaded = json.load(open(marker_path))
        if isinstance(loaded, dict) and isinstance(loaded.get("variants"), dict):
            marker = {"version": 1, "variants": dict(loaded["variants"])}
    except (OSError, ValueError):
        pass
    dirty = False
    need = []
    for v in variants:
        p = os.path.join(tmpdir, "ml_%s.jsonl" % v)
        info = marker["variants"].get(v)
        try:
            st = os.stat(p)
        except OSError:
            st = None
        valid = False
        if st is not None and st.st_size > 0:
            if (isinstance(info, dict) and info.get("records") == records
                    and info.get("size") == st.st_size):
                valid = True
            else:
                try:
                    valid = (_line_count(p) == records)
                except OSError:
                    valid = False
        if valid:
            new = {"records": records, "size": st.st_size}
            if info != new:
                marker["variants"][v] = new
                dirty = True
        else:
            if st is not None:
                try:
                    os.unlink(p)
                except OSError:
                    pass
            marker["variants"].pop(v, None)
            dirty = True
            need.append(v)
    if need:
        pre = subprocess.run(
            [sys.executable, BENCH, "--only-system", "__pregen__",
             "--records", str(records),
             "--variants", ",".join(need)],
            capture_output=True, text=True,
            env=dict(os.environ, FORKRUN_PREGEN_DIR=tmpdir))
        sys.stderr.write(pre.stdout or "")
        if pre.returncode != 0:
            return 1, "pregen rc=%d stderr=%s" % (
                pre.returncode, (pre.stderr or "")[-500:]), need
        for v in need:
            p = os.path.join(tmpdir, "ml_%s.jsonl" % v)
            try:
                st = os.stat(p)
                got = _line_count(p)
            except OSError as e:
                return 1, "pregen missing ml_%s.jsonl: %s" % (v, e), need
            if got != records:
                return 1, ("pregen incomplete for %s: lines=%d expected=%d"
                           % (v, got, records)), need
            marker["variants"][v] = {"records": records,
                                     "size": st.st_size}
    if dirty or not os.path.exists(marker_path):
        tmp = marker_path + ".tmp"
        try:
            with open(tmp, "w") as fh:
                json.dump(marker, fh, indent=1, sort_keys=True)
                fh.flush()
                os.fsync(fh.fileno())
            os.replace(tmp, marker_path)
        except OSError as e:
            return 1, "corpus marker write failed (%s): %s" % (
                marker_path, e), need
    return 0, None, need


def _variant_of(name):
    # forkrun-plugin-light-28w / forkrun-yyjson-medium-28w
    parts = name.split("-")
    for v in ("light", "medium", "heavy"):
        if v in parts:
            return v
    # Native systems (polars-native / duckdb-native) run the MEDIUM
    # variant only (bench_native) — map them explicitly so corpus
    # association (input_bytes/hash/MB-s) and the runner's timing
    # override see a real variant (FULLDRY round-4 review fix).
    if parts and parts[0] in ("polars", "duckdb"):
        return "medium"
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["aware", "dpl"], required=True)
    ap.add_argument("--tmpdir", required=True)
    ap.add_argument("--csv", required=True)
    ap.add_argument("--records", type=int, default=5000000)
    ap.add_argument("--workers", type=int, default=28)
    # Rental prep (WO-NUMA-DPL-RENTAL-PREP-1): competitor systems via
    # the same verbatim CLI.  DPL adaptation is only meaningful for
    # forkrun-plugin (the other systems have no forkrun.map call).
    ap.add_argument("--system", default="forkrun-plugin",
                    choices=["serial", "pool", "executor", "hf_datasets",
                             "ray", "rayfast", "polars", "duckdb",
                             "forkrun", "forkrun-plugin"])
    ap.add_argument("--dpl-zc", action="store_true",
                    help="DPL adaptation also injects dpl_zero_copy=True")
    ap.add_argument("--dpl-nodes", default="@4",
                    help="nodes injected by the DPL adaptation "
                         "(default @4; use '2' for physical NPS1 pairs)")
    # Variant scope passthrough (bench's own --variants flag): default
    # full set preserves historical behaviour exactly. The serial
    # competitor cell scopes to light only -- serial medium/heavy at
    # 5M records would burn ~1h of the T+20h rental budget on a
    # qualitatively known baseline (prep-2 decision, pre-registered
    # in the runbook S10 criteria discussion).
    ap.add_argument("--variants", default="light,medium,heavy")
    args = ap.parse_args()
    if args.mode == "dpl" and args.system != "forkrun-plugin":
        print("MLTIER_JSON " + json.dumps(
            {"error": "--mode dpl requires --system forkrun-plugin"}))
        return 1
    t_wrap0 = time.time()
    variants = [v.strip() for v in args.variants.split(",") if v.strip()]
    try:
        _storage = _rg.check_ml_corpus_storage(
            args.tmpdir, variants, args.records)
    except ValueError as e:
        print("MLTIER_JSON " + json.dumps({"error": str(e)}))
        return 1
    if not _storage["ok"]:
        print("MLTIER_JSON " + json.dumps({
            "error": "corpus storage preflight failed",
            "storage": _storage}))
        return 1
    os.makedirs(args.tmpdir, exist_ok=True)
    cli = [BENCH, "--records", str(args.records),
           "--variants", ",".join(variants),
           "--workers", str(args.workers),
           "--tmpdir", args.tmpdir]

    # Pregen step, mirroring run_isolated(): corpus generated in its
    # own throwaway process so no measuring process pays for it.
    corpora = {v: os.path.join(args.tmpdir, "ml_%s.jsonl" % v)
               for v in variants}
    prc, perr, _need = _validate_or_repair_corpora(
        args.tmpdir, variants, args.records)
    if prc != 0:
        print("MLTIER_JSON " + json.dumps(
            {"error": "pregen rc=%d" % prc, "stderr_tail": perr}))
        return prc

    bench_args = cli + ["--csv", args.csv]
    if args.mode == "aware":
        cmd = [sys.executable, BENCH, "--only-system", args.system] \
            + bench_args[1:]
        proc = subprocess.run(cmd, capture_output=True, text=True)
    else:
        zc_line = ("    k.setdefault('dpl_zero_copy', True)\n"
                   if args.dpl_zc else "")
        patch = (
            "import runpy, sys\n"
            f"sys.path.insert(0, {os.path.join(REPO, 'python')!r})\n"
            "import forkrun\n"
            "_orig = forkrun.map\n"
            "def _map_dpl(*a, **k):\n"
            f"    k.setdefault('nodes', {args.dpl_nodes!r})\n"
            "    k.setdefault('dpl', True)\n"
            "    k.setdefault('dpl_nodes', '')\n"
            "    k.setdefault('dpl_q', '2097152')\n"
            + zc_line +
            "    return _orig(*a, **k)\n"
            "forkrun.map = _map_dpl\n"
            f"sys.argv = {[BENCH, '--only-system', 'forkrun-plugin'] + bench_args[1:]!r}\n"
            f"runpy.run_path({BENCH!r}, run_name='__main__')\n"
        )
        proc = subprocess.run([sys.executable, "-c", patch],
                              capture_output=True, text=True)
    sys.stderr.write(proc.stdout or "")
    wall = time.time() - t_wrap0
    if proc.returncode != 0:
        print("MLTIER_JSON " + json.dumps(
            {"error": "bench rc=%d" % proc.returncode,
             "stderr_tail": (proc.stderr or "")[-800:],
             "wrapper_wall_s": round(wall, 3)}))
        return 1

    rows = []
    with open(args.csv, newline="") as fh:
        for r in csv.DictReader(fh):
            # Keep every row the bench produced for the requested
            # system (pool/executor emit e2e/prepart/lazy triples;
            # forkrun-plugin emits plugin + yyjson rows).  Filter by
            # the CSV mode column, not the name prefix: names are not
            # uniform (hf_datasets records as "hf-datasets-*").
            if args.system == "forkrun-plugin":
                if r["mode"] != "plugin":
                    continue
            elif r["mode"] != args.system:
                continue
            variant = _variant_of(r["name"])
            cpath = corpora.get(variant or "", "")
            ibytes = os.path.getsize(cpath) if cpath and \
                os.path.exists(cpath) else None
            rec_s = float(r["lines_per_s"])
            _ih, _ih_alg = _input_hash(cpath) if ibytes else (None, None)
            # Normalize native "out=N rows" notes to the runner's
            # out=N/total shape so the >=99% exactness bar applies
            # (bench_native counts rows; the runner regex would
            # otherwise pass it vacuously).
            _notes = r["notes"]
            _m = re.search(r"out=(\d+) rows", _notes)
            if _m and variant == "medium" and \
                    r["mode"] in ("polars", "duckdb"):
                _notes = re.sub(r"out=\d+ rows",
                                f"out={_m.group(1)}/{args.records} rows",
                                _notes)
            rows.append({
                "name": r["name"], "variant": variant,
                "kind": "yyjson" if "yyjson" in r["name"] else r["mode"],
                "lines_per_s": rec_s,
                "input_bytes": ibytes,
                "input_hash": _ih,
                "input_hash_alg": _ih_alg,
                "mb_per_s": (rec_s * ibytes / args.records / 1e6
                             if ibytes else None),
                "rss_mb": float(r["rss_mb"]),
                "notes": _notes,
            })
    payload = {
        "mode": args.mode,
        "system": args.system,
        "dpl_nodes": args.dpl_nodes if args.mode == "dpl" else None,
        "dpl_zero_copy": bool(args.dpl_zc),
        "records": args.records,
        "variants": variants,
        "workers": args.workers,
        "trials": 3,
        "warmup": 1,
        "rows": rows,
        "wrapper_wall_s": round(wall, 3),
        "bench_sha256": {s: _sha256(os.path.join(REPO, s))
                         for s in SOURCES
                         if os.path.exists(os.path.join(REPO, s))},
        "wrapper_sha256": _sha256(os.path.abspath(__file__)),
        "bench_cli": " ".join(bench_args),
    }
    print("MLTIER_JSON " + json.dumps(payload))
    return 0 if rows else 1


if __name__ == "__main__":
    sys.exit(main())
