#!/usr/bin/env python3
"""Perf-based flamegraph profiles for representative rental workloads.

Two-stage pipeline (same sampling/folding pipeline as the Fallow WO):
  perf record -F 99 -e cycles --call-graph dwarf,16384 --inherit
  -> perf script -> stackcollapse-perf.pl -> flamegraph.pl
  + perf report --stdio per rep

Stages:
  --stage record : run all perf captures for the selected workloads and
                   keep raw perf.data under <outdir>/tmp/raw/ (scratch).
                   Run NO other heavy work during this stage.
  --stage fold   : fold the recorded perf.data files, write per-rep
                   reports + aggregate SVGs, and remove raw scratch.
                   Safe to run concurrently with untimed fixture
                   prefetch (diag/pregenerate_fixtures.py) AFTER record
                   has finished: neither is a timing measurement.
  --stage all    : record then fold in one invocation (default).

Default preset (resolved from the rental manifest by attributes, so it
follows the Phase 0.5 chosen logical node counts):
  discard-dpl-aware  : wscale-pylocked-discard-dpl-n<dpl>-w<cores>
  discard-dpl-blind  : wscale-pylocked-discard-dpl-blind-n<dpl>-w<cores>
  discard-legacy     : wscale-pylocked-discard-legacy-n<legacy>-w<cores>
  yyjson-dpl-aware   : wscale-pylocked-yyjson-dpl-n<dpl>-w<cores>

Compact committed artifacts:
  <outdir>/summary.json
  <outdir>/env.json
  <outdir>/perf/<label>/<label>.cpu.svg
  <outdir>/perf/<label>/aggregate.folded.gz
  <outdir>/perf/<label>/r<N>/stacks.folded.gz
  <outdir>/perf/<label>/r<N>/perf.report.self.txt
  <outdir>/perf/<label>/r<N>/meta.json
  <outdir>/logs/...
Raw perf.data stays in <outdir>/tmp/raw/ only until fold (never commit tmp).

Perf privileges: direct perf is used when it works; if
perf_event_paranoid > 1 and `sudo -n` is available, perf runs via
`sudo -n env <whitelisted env> perf ...` so kernel symbols are included.
If neither works, fail with a clear diagnostic (never fabricate a profile).

Usage (from repo root, rental manifest generated with --cores 192):
  # 1) captures first, no concurrent heavy work
  python3 $G8/diag/perf_flamegraph.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
      --outdir results-rental-perf --reps 3 --stage record
  # 2) concurrently in tmux: fold profiles + prefetch Phase-2 fixtures
  python3 $G8/diag/perf_flamegraph.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
      --outdir results-rental-perf --reps 3 --stage fold
  python3 $G8/diag/pregenerate_fixtures.py --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
      --tags phase-core,phase-pipe
"""
import argparse
import gzip
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
G8 = HERE.parent
REPO = G8.parents[2]
RUNNER_PATH = G8 / "run_g8_benchmarks.py"
PERF_FREQ = 99
PERF_EVENT = "cycles"
CALL_GRAPH = "dwarf,16384"

# Values passed through `sudo -n env` when perf must run privileged.
# Never pass the full environment (tokens/secrets must not leak to argv).
_ENV_EXACT = {
    "PATH", "HOME", "TMPDIR", "TMP", "TEMP", "LANG", "LC_ALL", "LC_CTYPE",
    "PYTHONPATH", "LD_LIBRARY_PATH", "LD_PRELOAD", "TZ",
}


def utc_now():
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, str(path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def atomic_write_json(path, obj):
    path = Path(path)
    tmp = path.with_name(path.name + f".tmp.{os.getpid()}")
    with open(tmp, "w") as fh:
        json.dump(obj, fh, indent=1, sort_keys=True)
        fh.write("\n")
    os.replace(tmp, path)


def read_text(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def log(msg):
    print(f"[perf {utc_now()}] {msg}", flush=True)


def _cell_matches(c, cores, dpl_nodes, legacy_nodes, kind):
    if c.get("frontend") != "python-locked" or c.get("workers") != cores:
        return False
    cid = c.get("benchmark_id", "")
    dpl_suffix = f"-n{dpl_nodes}-w{cores}"
    legacy_suffix = f"-n{legacy_nodes}-w{cores}"
    if kind == "discard_dpl_aware":
        return (cid.startswith("wscale-pylocked-discard-dpl-n")
                and cid.endswith(dpl_suffix)
                and c.get("mode") == "dpl"
                and c.get("placement", "aware") == "aware"
                and c.get("payload_kind") == "discard"
                and c.get("workload") == "W1"
                and c.get("size_class") == "large"
                and c.get("global_nodes") == dpl_nodes
                and c.get("selected_nodes") == list(range(dpl_nodes))
                and not c.get("zero_copy") and not c.get("pread_only"))
    if kind == "discard_dpl_blind":
        return (cid.startswith("wscale-pylocked-discard-dpl-blind-n")
                and cid.endswith(dpl_suffix)
                and c.get("mode") == "dpl"
                and c.get("placement") == "blind"
                and c.get("payload_kind") == "discard"
                and c.get("workload") == "W1"
                and c.get("size_class") == "large"
                and c.get("global_nodes") == dpl_nodes
                and c.get("selected_nodes") == list(range(dpl_nodes))
                and not c.get("zero_copy") and not c.get("pread_only"))
    if kind == "discard_legacy":
        return (cid.startswith("wscale-pylocked-discard-legacy-n")
                and cid.endswith(legacy_suffix)
                and c.get("mode") == "legacy"
                and c.get("placement", "aware") == "aware"
                and c.get("payload_kind") == "discard"
                and c.get("workload") == "W1"
                and c.get("size_class") == "large"
                and c.get("global_nodes") == legacy_nodes
                and c.get("selected_nodes") == list(range(legacy_nodes)))
    if kind == "yyjson_dpl_aware":
        return (cid.startswith("wscale-pylocked-yyjson-dpl-n")
                and cid.endswith(dpl_suffix)
                and c.get("mode") == "dpl"
                and c.get("placement", "aware") == "aware"
                and c.get("payload_kind") == "plugin"
                and c.get("workload") == "ML-MEDIUM"
                and c.get("size_class") == "p2g"
                and c.get("global_nodes") == dpl_nodes
                and c.get("selected_nodes") == list(range(dpl_nodes))
                and not c.get("zero_copy") and not c.get("pread_only"))
    return False


PRESET = [
    ("discard-dpl-aware", "discard_dpl_aware"),
    ("discard-dpl-blind", "discard_dpl_blind"),
    ("discard-legacy", "discard_legacy"),
    ("yyjson-dpl-aware", "yyjson_dpl_aware"),
]


def select_cells(manifest, cores, dpl_nodes, legacy_nodes, explicit=None):
    cells = manifest.get("cells", [])
    byid = {c["benchmark_id"]: c for c in cells}
    if explicit:
        out = []
        for cid in [x.strip() for x in explicit.split(",") if x.strip()]:
            if cid not in byid:
                raise SystemExit(f"FATAL: cell {cid!r} not in manifest")
            out.append((cid, byid[cid]))
        return out
    out, problems = [], []
    for label, kind in PRESET:
        matches = [c for c in cells
                   if _cell_matches(c, cores, dpl_nodes, legacy_nodes, kind)]
        if len(matches) != 1:
            problems.append(
                f"{label}: expected 1 match for {kind} "
                f"(cores={cores} dpl_nodes={dpl_nodes} "
                f"legacy_nodes={legacy_nodes}), got {len(matches)}: "
                f"{[c['benchmark_id'] for c in matches]}")
            continue
        out.append((label, matches[0]))
    if problems:
        raise SystemExit(
            "FATAL: cannot resolve profile preset cells:\n  "
            + "\n  ".join(problems)
            + "\n  (generate the rental manifest with --cores 192 and "
              "chosen node counts, or pass --cells explicitly)")
    return out


def resolve_flamegraph_dir(arg):
    cands = []
    if arg:
        cands.append(arg)
    if os.environ.get("G8_FLAMEGRAPH_DIR"):
        cands.append(os.environ["G8_FLAMEGRAPH_DIR"])
    cands += [os.path.expanduser("~/FlameGraph"), "/opt/FlameGraph",
              "/mnt/ramdisk/FlameGraph"]
    for cand in cands:
        p = Path(cand)
        if ((p / "stackcollapse-perf.pl").is_file()
                and (p / "flamegraph.pl").is_file()):
            return p, p / "stackcollapse-perf.pl", p / "flamegraph.pl"
    raise SystemExit(
        "FATAL: FlameGraph scripts not found (need stackcollapse-perf.pl + "
        "flamegraph.pl). Clone pinned checkout during setup:\n"
        "  git clone https://github.com/brendangregg/FlameGraph.git "
        "$HOME/FlameGraph\n"
        "  git -C $HOME/FlameGraph checkout "
        "41fee1f99f9276008b7cd112fca19dc3ea84ac32\n"
        "or pass --flamegraph-dir / G8_FLAMEGRAPH_DIR.")


def perl_cmd(path):
    return [str(path)] if os.access(str(path), os.X_OK) else ["perl", str(path)]


class PerfTool:
    """Perf invocation/privilege probe and command builder."""

    def __init__(self, tmp_dir):
        self.perf = os.environ.get("G8_PERF") or shutil.which("perf") or "perf"
        self.paranoid = read_text("/proc/sys/kernel/perf_event_paranoid")
        self.prefix = []
        self.privilege = "direct"
        tmp_dir = Path(tmp_dir)
        tmp_dir.mkdir(parents=True, exist_ok=True)
        self.version = self._version()
        self._probe(tmp_dir)

    def _version(self):
        try:
            p = subprocess.run([self.perf, "--version"], capture_output=True,
                               text=True, timeout=15)
            return (p.stdout or p.stderr).strip() or None
        except Exception as e:  # noqa: BLE001
            return f"unavailable: {e}"

    def _probe(self, tmp_dir):
        probe = tmp_dir / f"perf-probe-{os.getpid()}.data"
        direct_cmd = [self.perf, "record", "-F", str(PERF_FREQ),
                      "-e", PERF_EVENT, "--call-graph", CALL_GRAPH,
                      "-o", str(probe), "--", "true"]
        direct = subprocess.run(direct_cmd, capture_output=True, text=True,
                                timeout=60)
        try:
            probe.unlink()
        except OSError:
            pass
        if direct.returncode == 0:
            try:
                par = int(self.paranoid) if self.paranoid is not None else 99
            except ValueError:
                par = 99
            # Prefer sudo when paranoid blocks kernel sampling and sudo is
            # available; otherwise direct user-space profiling is fine.
            if par <= 1:
                return
            if shutil.which("sudo") and self._probe_sudo(tmp_dir):
                self.prefix = ["sudo", "-n"]
                self.privilege = "sudo"
            return
        if shutil.which("sudo") and self._probe_sudo(tmp_dir):
            self.prefix = ["sudo", "-n"]
            self.privilege = "sudo"
            return
        msg = ((direct.stderr or direct.stdout) or "").strip()[-600:]
        raise SystemExit(
            "FATAL: perf record probe failed (event=cycles, call-graph "
            f"dwarf). perf={self.perf} version={self.version} "
            f"perf_event_paranoid={self.paranoid}.\n{msg}\n"
            "Install linux-tools for this kernel; if the PMU/paranoid policy "
            "blocks recording, record SKIPPED — PERF UNAVAILABLE in STATUS "
            "and continue without fabricating profiles.")

    def _probe_sudo(self, tmp_dir):
        probe = tmp_dir / f"perf-probe-sudo-{os.getpid()}.data"
        cmd = ["sudo", "-n", self.perf, "record", "-F", str(PERF_FREQ),
               "-e", PERF_EVENT, "--call-graph", CALL_GRAPH,
               "-o", str(probe), "--", "true"]
        try:
            p = subprocess.run(cmd, capture_output=True, text=True,
                               timeout=60)
            rc = p.returncode
        except Exception:  # noqa: BLE001
            rc = 1
        try:
            probe.unlink()
        except OSError:
            pass
        return rc == 0

    def _env_args(self, env):
        return [f"{k}={v}" for k, v in sorted(env.items())
                if k in _ENV_EXACT or k.startswith("FORKRUN_")]

    def with_env(self, cmd, env):
        if not self.prefix:
            return list(cmd)
        return self.prefix + ["env"] + self._env_args(env) + list(cmd)

    def simple(self, args):
        return self.prefix + [self.perf] + list(args)

    def record_cmd(self, perf_data, argv, env):
        args = [self.perf, "record", "-F", str(PERF_FREQ),
                "-e", PERF_EVENT, "--call-graph", CALL_GRAPH, "--inherit",
                "-o", str(perf_data), "--"] + list(argv)
        return self.with_env(args, env)


def _sudo_chown(outdir):
    if not shutil.which("sudo"):
        return
    subprocess.run(["sudo", "-n", "chown", "-R",
                    f"{os.getuid()}:{os.getgid()}", str(outdir)],
                   capture_output=True, timeout=120)


def _attestation_error(analyze_mod, cell, report):
    row = {
        "mode": cell.get("mode"),
        "placement": cell.get("placement", "aware"),
        "selected_nodes": cell.get("selected_nodes"),
        "global_nodes": cell.get("global_nodes"),
        "q_bytes": cell.get("q_bytes"),
        "evidence": {"dpl_report": report},
    }
    if cell.get("mode") == "dpl" and cell.get("placement", "aware") == "aware":
        return analyze_mod._aware_attestation_invalid_reason(row)
    if cell.get("mode") == "dpl" and cell.get("placement") == "blind":
        if not isinstance(report, dict):
            return "missing dpl_report"
        if report.get("placement_mode") != "numa-blind":
            return "dpl_report.placement_mode != numa-blind"
    return None


def fold_perfdata(perf, perf_data, rep_dir, rep_stub, stackcollapse):
    """perf script -> stackcollapse -> folded.gz + perf report."""
    rep_dir = Path(rep_dir)
    rep_dir.mkdir(parents=True, exist_ok=True)
    script_path = rep_dir / f".{rep_stub}.perf.script"
    script_err = rep_dir / f"{rep_stub}.perf-script.stderr"
    tool = perf.simple(["script", "-i", str(perf_data), "-F",
                        "comm,pid,tid,time,event,ip,sym,dso"])
    with open(script_path, "wb") as out_fh, open(script_err, "wb") as err_fh:
        p = subprocess.run(tool, stdout=out_fh, stderr=err_fh, timeout=900)
    if p.returncode != 0:
        raise RuntimeError("perf script failed: "
                           + (read_text(script_err) or "")[-800:])
    folded = rep_dir / f"{rep_stub}.folded"
    with open(script_path, "rb") as in_fh, open(folded, "wb") as out_fh:
        p2 = subprocess.run(perl_cmd(stackcollapse), stdin=in_fh,
                            stdout=out_fh, stderr=subprocess.PIPE,
                            timeout=900)
    if p2.returncode != 0:
        raise RuntimeError("stackcollapse-perf.pl failed: "
                           + (p2.stderr or b"")[-800:].decode("utf-8", "replace"))
    folded_gz = rep_dir / f"{rep_stub}.folded.gz"
    with open(folded, "rb") as src, gzip.open(folded_gz, "wb") as dst:
        shutil.copyfileobj(src, dst)
    samples = count_samples_file(folded)
    report_txt = rep_dir / f"{rep_stub}.perf.report.self.txt"
    report_err = rep_dir / f"{rep_stub}.perf-report.stderr"
    tool_r = perf.simple(["report", "-i", str(perf_data), "--stdio",
                          "--sort", "comm,pid,dso,symbol", "--no-children",
                          "--percent-limit", "0.5"])
    with open(report_txt, "wb") as out_fh, open(report_err, "wb") as err_fh:
        pr = subprocess.run(tool_r, stdout=out_fh, stderr=err_fh, timeout=900)
    report_ok = pr.returncode == 0 and report_txt.stat().st_size > 0
    for pth in (script_path, folded, script_err):
        try:
            pth.unlink()
        except OSError:
            pass
    if report_ok:
        try:
            report_err.unlink()
        except OSError:
            pass
    return {
        "folded_gz": str(folded_gz),
        "samples": samples,
        "report": str(report_txt) if report_ok else None,
        "report_ok": report_ok,
        "report_error": None if report_ok else read_text(report_err),
    }


def count_samples_file(path):
    total = 0
    with open(path, errors="replace") as fh:
        for line in fh:
            if not line.strip():
                continue
            try:
                total += int(line.rsplit(" ", 1)[1])
            except (ValueError, IndexError):
                pass
    return total


def aggregate_folded(folded_paths, out_gz):
    counts = {}
    for p in folded_paths:
        with gzip.open(p, "rt", errors="replace") as fh:
            for line in fh:
                line = line.rstrip("\n")
                if not line:
                    continue
                try:
                    stack, cnt = line.rsplit(" ", 1)
                    counts[stack] = counts.get(stack, 0) + int(cnt)
                except (ValueError, IndexError):
                    continue
    out_gz = Path(out_gz)
    with gzip.open(out_gz, "wt") as fh:
        for stack, cnt in sorted(counts.items()):
            fh.write(f"{stack} {cnt}\n")
    return out_gz, sum(counts.values())


def make_svg(folded_gz, out_svg, title, flamegraph):
    out_svg = Path(out_svg)
    out_svg.parent.mkdir(parents=True, exist_ok=True)
    # subprocess stdin must be a real fd with already-decompressed bytes;
    # GzipFile.fileno() points at the compressed file, not the decoded stream.
    plain = out_svg.with_name("." + out_svg.name + ".folded.tmp")
    try:
        with gzip.open(folded_gz, "rb") as src, open(plain, "wb") as dst:
            shutil.copyfileobj(src, dst)
        with open(plain, "rb") as in_fh, open(out_svg, "wb") as out_fh:
            p = subprocess.run(perl_cmd(flamegraph) +
                               ["--title", title, "--countname", "samples"],
                               stdin=in_fh, stdout=out_fh,
                               stderr=subprocess.PIPE, timeout=900)
        if p.returncode != 0:
            raise RuntimeError(
                "flamegraph.pl failed: "
                + (p.stderr or b"")[-800:].decode("utf-8", "replace"))
    finally:
        try:
            plain.unlink()
        except OSError:
            pass
    return out_svg


def build_env(runner, manifest, perf, fg_dir):
    env = {}
    try:
        env["snapshot"] = runner.env_snapshot()
    except Exception as e:  # noqa: BLE001
        env["snapshot_error"] = str(e)
    try:
        env["resource"] = runner._rg.environment_capture()
    except Exception as e:  # noqa: BLE001
        env["resource_error"] = str(e)
    env["perf"] = {
        "binary": perf.perf,
        "version": perf.version,
        "privilege": perf.privilege,
        "perf_event_paranoid": perf.paranoid,
        "event": PERF_EVENT,
        "frequency_hz": PERF_FREQ,
        "call_graph": CALL_GRAPH,
        "inherit": True,
    }
    env["flamegraph_dir"] = str(fg_dir)
    env["manifest"] = str(manifest.get("_path", ""))
    env["manifest_source_commit"] = manifest.get("source_commit")
    env["fallow_env"] = {
        k: os.environ.get(k) for k in
        ("FORKRUN_FALLOW_QUANTUM", "FORKRUN_FALLOW_TELEMETRY")
    }
    env["created_utc"] = utc_now()
    return env


def record_stage(args, manifest, selected, runner, perf, outdir, summary,
                 summary_path):
    """Run all perf captures only; preserve raw perf.data under tmp/raw."""
    cells = [c for _, c in selected]
    # build plugins under scratch tmp/ (never part of the compact
    # committed profile artifact directory)
    plugins = runner.build_plugins(cells, str(outdir / "tmp"))
    drivers_dir = outdir / "tmp" / "drivers"
    drivers_dir.mkdir(parents=True, exist_ok=True)
    analyze_mod = load_module("_g8_analyze_perf_profile",
                              HERE / "analyze_runs.py")
    any_failure = False
    t_all = time.monotonic()
    for label, cell in selected:
        wdir = outdir / "perf" / label
        wdir.mkdir(parents=True, exist_ok=True)
        workload = {
            "label": label,
            "benchmark_id": cell["benchmark_id"],
            "cell": {k: cell.get(k) for k in (
                "mode", "frontend", "workload", "size_class", "input_bytes",
                "workers", "global_nodes", "selected_nodes", "q_bytes",
                "placement", "payload_kind", "plugin_fn", "tags")},
            "reps": [],
            "aggregate": None,
            "valid": False,
            "errors": [],
        }
        summary["workloads"].append(workload)
        w_start = time.monotonic()
        try:
            fixture = Path(runner.fixture_path(cell["workload"],
                                               cell["size_class"]))
            if fixture.stat().st_size != cell["input_bytes"]:
                raise RuntimeError(
                    f"fixture size {fixture.stat().st_size} != "
                    f"{cell['input_bytes']}: {fixture}")
        except Exception as e:  # noqa: BLE001
            workload["errors"].append(f"fixture: {e}")
            any_failure = True
            atomic_write_json(summary_path, summary)
            continue
        for rep in range(args.reps):
            rep_dir = wdir / f"r{rep}"
            rep_dir.mkdir(parents=True, exist_ok=True)
            work = outdir / "tmp" / f"work-{label}-r{rep}"
            if work.exists():
                shutil.rmtree(work)
            work.mkdir(parents=True)
            out_path = work / "out.bin"
            report_path = work / "report.json"
            pidf = work / "ingest.pid"
            tmpdir = work / "tmp"
            tmpdir.mkdir()
            perf_data = work / "perf.data"
            rep_meta = {
                "rep": rep, "record_ok": False, "valid": False,
                "rc": None, "map_ms": None, "wall_s": None,
                "perf_data_bytes": None, "perf_data_sha256": None,
                "raw_perf_data": None, "samples": None,
                "errors": [], "warnings": [],
                "stdout": None, "stderr": None,
                "folded_gz": None, "report": None,
                "dpl_report": None,
            }
            workload["reps"].append(rep_meta)
            atomic_write_json(summary_path, summary)
            try:
                if cell.get("frontend") == "bash":
                    argv, env = runner.bash_command(
                        cell, str(fixture), str(out_path), str(report_path),
                        str(pidf), plugins, pipe_input=False)
                else:
                    argv, env = runner.py_command(
                        cell, str(fixture), str(out_path), str(pidf),
                        str(drivers_dir), plugins, str(report_path),
                        pipe_input=False)
                env = dict(env)
                env["TMPDIR"] = str(tmpdir)
                cmd = perf.record_cmd(perf_data, argv, env)
                stderr_path = outdir / "logs" / f"{label}-r{rep}.stderr"
                stdout_path = outdir / "logs" / f"{label}-r{rep}.stdout"
                rep_meta["stderr"] = str(stderr_path)
                rep_meta["stdout"] = str(stdout_path)
                timeout_s = max(int(cell.get("timeout_s") or 300) + 180, 300)
                t0 = time.monotonic()
                with open(stderr_path, "wb") as err_fh:
                    rc, ev_extra, out_text = runner._run_timed(
                        cmd, env, timeout_s, err_fh, capture_stdout=True)
                wall = time.monotonic() - t0
                Path(stdout_path).write_text(out_text or "")
                rep_meta["rc"] = rc
                rep_meta["wall_s"] = round(wall, 6)
                m = re.search(r"G8_MAP_NS=(\d+)", out_text or "")
                if m:
                    rep_meta["map_ms"] = round(int(m.group(1)) / 1e6, 3)
                if ev_extra:
                    rep_meta["runner_events"] = ev_extra
                if rc != 0:
                    rep_meta["errors"].append(
                        f"rc={rc}; stderr_tail="
                        f"{(read_text(stderr_path) or '')[-600:]}")
                if not perf_data.exists() or perf_data.stat().st_size == 0:
                    rep_meta["errors"].append("perf.data missing/empty")
                else:
                    rep_meta["perf_data_bytes"] = perf_data.stat().st_size
                    rep_meta["perf_data_sha256"] = sha256_file(perf_data)
                if report_path.exists():
                    try:
                        dpl_rep = json.loads(report_path.read_text())
                        rep_meta["dpl_report"] = {
                            k: dpl_rep.get(k) for k in (
                                "mode", "Q", "num_nodes", "executor_count",
                                "placement_mode", "placement_degraded",
                                "total_acquired", "total_materialized",
                                "failed", "transfer", "zero_copy",
                                "attach_mode")
                        }
                        err = _attestation_error(analyze_mod, cell, dpl_rep)
                        if err:
                            rep_meta["errors"].append(
                                f"placement attestation: {err}")
                    except Exception as e:  # noqa: BLE001
                        rep_meta["errors"].append(f"bad dpl_report: {e}")
                elif cell.get("mode") == "dpl":
                    rep_meta["errors"].append("missing DPL report")
                rep_meta["output_bytes"] = (
                    out_path.stat().st_size if out_path.exists() else None)
                rep_meta["record_ok"] = (
                    rc == 0 and not rep_meta["errors"]
                    and bool(rep_meta.get("perf_data_bytes")))
                if perf_data.exists() and perf_data.stat().st_size:
                    raw_dir = outdir / "tmp" / "raw"
                    raw_dir.mkdir(parents=True, exist_ok=True)
                    raw_dst = raw_dir / f"{label}-r{rep}.perf.data"
                    shutil.move(str(perf_data), str(raw_dst))
                    rep_meta["raw_perf_data"] = str(raw_dst)
            except Exception as e:  # noqa: BLE001
                rep_meta["errors"].append(f"record: {e}")
            finally:
                if perf.prefix:
                    try:
                        _sudo_chown(outdir)
                    except Exception:  # noqa: BLE001
                        pass
                shutil.rmtree(work, ignore_errors=True)
                atomic_write_json(rep_dir / "meta.json", rep_meta)
                atomic_write_json(summary_path, summary)
            if not rep_meta["record_ok"]:
                any_failure = True
            log(f"record {label} r{rep}: record_ok={rep_meta['record_ok']} "
                f"rc={rep_meta['rc']} map_ms={rep_meta['map_ms']} "
                f"raw_bytes={rep_meta['perf_data_bytes']} "
                f"errors={rep_meta['errors']}")
        workload["elapsed_record_s"] = round(time.monotonic() - w_start, 3)
    summary["totals"] = {
        "elapsed_s": round(time.monotonic() - t_all, 3),
        "reps": sum(len(w["reps"]) for w in summary["workloads"]),
        "recorded_reps": sum(1 for w in summary["workloads"]
                             for r in w["reps"] if r.get("record_ok")),
        "workloads_total": len(summary["workloads"]),
    }
    summary["stage"] = "record"
    atomic_write_json(summary_path, summary)
    log(f"record complete: {summary['totals']} -> {summary_path}")
    return 2 if any_failure else 0


def fold_stage(args, outdir, summary, summary_path, stackcollapse, flamegraph,
               runner=None, manifest=None, perf=None, fg_dir=None):
    """Fold recorded perf.data files and write compact profile artifacts."""
    t_all = time.monotonic()
    any_failure = False
    for workload in summary.get("workloads", []):
        w_start = time.monotonic()
        label = workload["label"]
        cell = workload.get("cell") or {}
        wdir = outdir / "perf" / label
        wdir.mkdir(parents=True, exist_ok=True)
        valid_folded = []
        for rep_meta in workload.get("reps", []):
            rep = rep_meta.get("rep")
            raw = rep_meta.get("raw_perf_data")
            rep_dir = wdir / f"r{rep}"
            if not raw or not Path(raw).exists():
                if rep_meta.get("record_ok") and not rep_meta.get("folded_gz"):
                    rep_meta["errors"].append("raw perf.data missing for fold")
                rep_meta["valid"] = False
                continue
            if not perf_data_nonzero(raw):
                rep_meta["errors"].append("raw perf.data empty")
                rep_meta["valid"] = False
                continue
            try:
                fold = fold_perfdata(perf, raw, rep_dir, "stacks",
                                     stackcollapse)
                rep_meta.update(fold)
                rep_meta["samples"] = fold["samples"]
                if fold.get("report_error"):
                    rep_meta["warnings"].append(
                        "perf report: " + str(fold["report_error"])[:300])
            except Exception as e:  # noqa: BLE001
                rep_meta["errors"].append(f"fold: {e}")
            rep_meta["valid"] = (
                bool(rep_meta.get("record_ok"))
                and not rep_meta["errors"]
                and rep_meta.get("folded_gz") is not None)
            if rep_meta["valid"] and rep_meta.get("folded_gz"):
                valid_folded.append(rep_meta["folded_gz"])
                if not args.keep_raw:
                    try:
                        Path(raw).unlink()
                        rep_meta["raw_perf_data"] = None
                    except OSError:
                        pass
            atomic_write_json(rep_dir / "meta.json", rep_meta)
            atomic_write_json(summary_path, summary)
            log(f"fold {label} r{rep}: valid={rep_meta['valid']} "
                f"samples={rep_meta.get('samples')} "
                f"errors={rep_meta['errors']}")
        if valid_folded:
            try:
                agg_gz = wdir / "aggregate.folded.gz"
                _, agg_samples = aggregate_folded(valid_folded, agg_gz)
                n = cell.get("global_nodes")
                w = cell.get("workers")
                title = (f"{label} — {workload.get('benchmark_id')} "
                         f"(n={n} w={w}, aggregate "
                         f"{len(valid_folded)}/{args.reps} reps, "
                         f"{PERF_EVENT} @{PERF_FREQ}Hz)")
                svg = wdir / f"{label}.cpu.svg"
                make_svg(agg_gz, svg, title, flamegraph)
                workload["aggregate"] = {
                    "svg": str(svg),
                    "folded_gz": str(agg_gz),
                    "samples": agg_samples,
                    "valid_reps": len(valid_folded),
                    "svg_bytes": svg.stat().st_size,
                }
            except Exception as e:  # noqa: BLE001
                workload["errors"].append(f"aggregate: {e}")
        workload["valid"] = (
            len(valid_folded) == args.reps and not workload["errors"])
        workload["elapsed_fold_s"] = round(time.monotonic() - w_start, 3)
        if not workload["valid"]:
            any_failure = True
        atomic_write_json(summary_path, summary)
        log(f"fold {label}: valid={workload['valid']} "
            f"reps={len(valid_folded)}/{args.reps}")
    summary["totals"] = {
        "elapsed_fold_s": round(time.monotonic() - t_all, 3),
        "reps": sum(len(w["reps"]) for w in summary.get("workloads", [])),
        "valid_reps": sum(1 for w in summary.get("workloads", [])
                          for r in w["reps"] if r.get("valid")),
        "samples": sum((r.get("samples") or 0)
                       for w in summary.get("workloads", [])
                       for r in w["reps"]),
        "workloads_valid": sum(1 for w in summary.get("workloads", [])
                               if w.get("valid")),
        "workloads_total": len(summary.get("workloads", [])),
    }
    summary["stage"] = "fold"
    if runner is not None and manifest is not None and perf is not None:
        atomic_write_json(outdir / "env.json",
                          build_env(runner, manifest, perf, fg_dir))
    atomic_write_json(summary_path, summary)
    # cleanup tmp if no raw needed; preserve on failures for retry
    raw_left = any(r.get("raw_perf_data")
                   for w in summary.get("workloads", [])
                   for r in w.get("reps", []))
    if not args.keep_raw and not raw_left:
        shutil.rmtree(outdir / "tmp", ignore_errors=True)
    log(f"fold complete: {summary['totals']} -> {summary_path}")
    return 2 if any_failure else 0


def perf_data_nonzero(path):
    try:
        return Path(path).stat().st_size > 0
    except OSError:
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--outdir", required=True)
    ap.add_argument("--cores", type=int, default=None)
    ap.add_argument("--dpl-nodes", type=int, default=None)
    ap.add_argument("--legacy-nodes", type=int, default=None)
    ap.add_argument("--cells", default=None,
                    help="explicit comma-separated benchmark ids "
                         "(default: 4-cell 192-worker preset)")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--flamegraph-dir", default=None)
    ap.add_argument("--keep-raw", action="store_true")
    ap.add_argument("--stage", choices=("all", "record", "fold"),
                    default="all")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    manifest_path = Path(args.manifest).resolve()
    outdir = Path(args.outdir).resolve()
    with open(manifest_path) as fh:
        manifest = json.load(fh)
    manifest["_path"] = str(manifest_path)
    rental = manifest.get("rental") or {}
    cores = (args.cores if args.cores is not None
             else rental.get("cores") or 192)
    dpl_nodes = (args.dpl_nodes if args.dpl_nodes is not None
                 else rental.get("dpl_nodes") or rental.get("phys_nodes"))
    legacy_nodes = (args.legacy_nodes if args.legacy_nodes is not None
                    else rental.get("legacy_nodes") or rental.get("phys_nodes"))
    if dpl_nodes is None or legacy_nodes is None:
        raise SystemExit("FATAL: cannot determine node counts from manifest "
                         "rental metadata; pass --dpl-nodes/--legacy-nodes")
    selected = select_cells(manifest, cores, dpl_nodes, legacy_nodes,
                            explicit=args.cells)
    fg_dir, stackcollapse, flamegraph = resolve_flamegraph_dir(
        args.flamegraph_dir)

    if args.dry_run:
        print(json.dumps({
            "manifest": str(manifest_path),
            "cores": cores, "dpl_nodes": dpl_nodes,
            "legacy_nodes": legacy_nodes, "reps": args.reps,
            "stage": args.stage, "flamegraph_dir": str(fg_dir),
            "cells": [{"label": label,
                       "benchmark_id": c["benchmark_id"],
                       "mode": c.get("mode"),
                       "placement": c.get("placement", "aware"),
                       "workers": c.get("workers"),
                       "global_nodes": c.get("global_nodes"),
                       "selected_nodes": c.get("selected_nodes")}
                      for label, c in selected],
        }, indent=1))
        return 0

    runner = load_module("_g8_runner_perf_profile", RUNNER_PATH)
    runner.SIZES = dict(manifest.get("sizes", {}))
    outdir.mkdir(parents=True, exist_ok=True)
    (outdir / "tmp").mkdir(exist_ok=True)
    (outdir / "logs").mkdir(exist_ok=True)
    summary_path = outdir / "summary.json"

    if args.stage == "fold":
        if not summary_path.exists():
            raise SystemExit(f"FATAL: --stage fold needs existing "
                             f"{summary_path} (run --stage record first)")
        with open(summary_path) as fh:
            summary = json.load(fh)
        perf = PerfTool(outdir / "tmp")
        log(f"perf={perf.perf} version={perf.version} "
            f"privilege={perf.privilege} paranoid={perf.paranoid} "
            f"flamegraph={fg_dir}")
        return fold_stage(args, outdir, summary, summary_path,
                          stackcollapse, flamegraph, runner=runner,
                          manifest=manifest, perf=perf, fg_dir=fg_dir)

    perf = PerfTool(outdir / "tmp")
    perf_env = build_env(runner, manifest, perf, fg_dir)
    atomic_write_json(outdir / "env.json", perf_env)
    log(f"perf={perf.perf} version={perf.version} "
        f"privilege={perf.privilege} paranoid={perf.paranoid} "
        f"flamegraph={fg_dir}")
    summary = {
        "schema": "g8-perf-flamegraph/1",
        "created_utc": utc_now(),
        "source_commit": perf_env.get("snapshot", {}).get("source_commit"),
        "manifest": str(manifest_path),
        "cores": cores, "dpl_nodes": dpl_nodes,
        "legacy_nodes": legacy_nodes, "reps": args.reps,
        "perf": perf_env["perf"], "flamegraph_dir": str(fg_dir),
        "fallow_env": perf_env["fallow_env"],
        "workloads": [],
    }
    rc_rec = record_stage(args, manifest, selected, runner, perf, outdir,
                          summary, summary_path)
    if args.stage == "record":
        return rc_rec
    with open(summary_path) as fh:
        summary = json.load(fh)
    rc_fold = fold_stage(args, outdir, summary, summary_path,
                         stackcollapse, flamegraph, runner=runner,
                         manifest=manifest, perf=perf, fg_dir=fg_dir)
    return 2 if (rc_rec or rc_fold) else 0


if __name__ == "__main__":
    sys.exit(main())
