#!/usr/bin/env python3
"""Fallow-quantum benchmark + telemetry harness (WO-DPL-FALLOW-2M-COALESCING).

Reuses the existing G8 manifest cell definitions, G8 py_command driver
template, and G8 plugin builder unchanged. Adds:
  - run / matrix (paired/interleaved policies; telemetry off/on)
  - perf stat (selected event set or -d, repeated runs)
  - perf record + perf script -> stackcollapse -> flamegraph + perf report
  - external memfd st_blocks peak monitor + global shmem/THP counter deltas
  - validation of rc, DPL report totals, output byte count + xxh3 digest
  - Fallow telemetry JSON collection (when the candidate build supports it)
"""
import argparse
import importlib.util
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
FLAMEGRAPH_DIR = Path("/mnt/ramdisk/FlameGraph")
STACKCOLLAPSE = FLAMEGRAPH_DIR / "stackcollapse-perf.pl"
FLAMEGRAPH = FLAMEGRAPH_DIR / "flamegraph.pl"
PERF = shutil.which("perf") or "perf"
POLICY_BYTES = {"4K": 4096, "2M": 2 * 1024 * 1024,
                "4M": 4 * 1024 * 1024, "8M": 8 * 1024 * 1024}
POLICIES = ["baseline", "4K", "2M", "4M", "8M"]
SELECTED_EVENTS = ("cycles,instructions,branches,branch-misses,"
                   "cache-references,cache-misses,task-clock,"
                   "context-switches,cpu-migrations,page-faults")
THP_VMSTAT_KEYS = (
    "thp_file_alloc", "thp_file_fallback", "thp_file_mapped",
    "thp_split_page", "thp_split_page_failed", "thp_split_pmd",
    "thp_deferred_split_page", "nr_shmem", "nr_shmem_hugepages",
    "nr_shmem_pmdmapped",
)

try:
    import xxhash as _xxhash
except Exception:  # noqa: BLE001
    _xxhash = None


def hash_xxh3(path):
    h = _xxhash.xxh3_128() if _xxhash else __import__("hashlib").sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def read_json(path):
    with open(path) as fh:
        return json.load(fh)


def spec_load():
    return read_json(HERE / "cases.json")


def load_case(spec, name, repo):
    c = next((x for x in spec["cases"] if x["name"] == name), None)
    if c is None:
        raise SystemExit(f"unknown case {name}")
    c = dict(c)
    c["_repo"] = str(Path(repo).resolve())
    manifest = read_json(Path(repo) / c["manifest"])
    cells = {x["benchmark_id"]: x for x in manifest["cells"]}
    if c["benchmark_id"] not in cells:
        raise SystemExit(f"cell {c['benchmark_id']} not in {c['manifest']}")
    c["_cell"] = cells[c["benchmark_id"]]
    c["_fixture_path"] = Path(spec["fixture_dir"]) / c["fixture"]
    if c["_fixture_path"].stat().st_size != c["input_bytes"]:
        raise SystemExit(f"fixture size mismatch for {c['name']}")
    return c


def load_g8(repo):
    g8_path = Path(repo) / "dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/run_g8_benchmarks.py"
    spec = importlib.util.spec_from_file_location(f"_g8_{abs(hash(str(g8_path)))}", str(g8_path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def patch_driver_split(src):
    pat = re.compile(
        r'(    _out = forkrun\.map\([^\n]*\n(?:[^\n]*\n)*?)'
        r'(    _data = b"".join\(bytes\(_x\) for _x in _out\)\n)')
    def repl(m):
        return ("    _fallow_map_t0 = _time.perf_counter_ns()\n" +
                m.group(1) +
                "    _fallow_map_ns = _time.perf_counter_ns() - _fallow_map_t0\n"
                "    _fallow_join_t0 = _time.perf_counter_ns()\n" +
                m.group(2) +
                "    _fallow_join_ns = _time.perf_counter_ns() - _fallow_join_t0\n")
    new, n = pat.subn(repl, src)
    if n:
        new = new.replace(
            'print("G8_MAP_NS=%d" % (_time.perf_counter_ns() - _t0), flush=True)',
            'print("G8_MAP_NS=%d" % (_time.perf_counter_ns() - _t0), flush=True)\n'
            'if "_fallow_map_ns" in globals():\n'
            '    print("FALLOW_MAP_ONLY_NS=%d FALLOW_JOIN_NS=%d" % '
            '(_fallow_map_ns, _fallow_join_ns), flush=True)')
    return new, n


def thp_snapshot():
    out = {"sysfs": {}, "vmstat": {}, "meminfo": {}}
    for p in ("/sys/kernel/mm/transparent_hugepage/enabled",
              "/sys/kernel/mm/transparent_hugepage/shmem_enabled",
              "/sys/kernel/mm/transparent_hugepage/hpage_pmd_size"):
        try:
            out["sysfs"][os.path.basename(p)] = open(p).read().strip()
        except OSError:
            out["sysfs"][os.path.basename(p)] = None
    try:
        sizes = sorted(Path("/sys/kernel/mm/transparent_hugepage").glob("hugepages-*"))
    except Exception:  # noqa: BLE001
        sizes = []
    out["mthp"] = {}
    for d in sizes:
        ent = {}
        for f in ("enabled", "shmem_enabled"):
            try:
                ent[f] = (d / f).read_text().strip()
            except OSError:
                pass
        stats = {}
        for f in ("shmem_alloc", "shmem_fallback", "shmem_fallback_charge",
                  "split", "split_failed"):
            try:
                stats[f] = int((d / "stats" / f).read_text().strip())
            except Exception:  # noqa: BLE001
                pass
        ent["stats"] = stats
        out["mthp"][d.name] = ent
    try:
        for line in open("/proc/vmstat"):
            k, _, v = line.partition(" ")
            if k in THP_VMSTAT_KEYS:
                out["vmstat"][k] = int(v)
    except OSError:
        pass
    try:
        for line in open("/proc/meminfo"):
            k, _, v = line.partition(":")
            if k in ("Shmem", "ShmemHugePages", "ShmemPmdMapped"):
                out["meminfo"][k] = int(v.split()[0]) * 1024
    except OSError:
        pass
    return out


def thp_delta(before, after):
    out = {"mthp": {}, "vmstat": {}, "meminfo": {}}
    for size in before.get("mthp", {}):
        b = before["mthp"][size].get("stats", {})
        a = after.get("mthp", {}).get(size, {}).get("stats", {})
        d = {k: a.get(k, 0) - b.get(k, 0) for k in a}
        if any(d.values()):
            out["mthp"][size] = d
    for k in after.get("vmstat", {}):
        d = after["vmstat"][k] - before.get("vmstat", {}).get(k, 0)
        if d:
            out["vmstat"][k] = d
    for k in after.get("meminfo", {}):
        out["meminfo"][k] = after["meminfo"][k] - before.get("meminfo", {}).get(k, 0)
    return out


class Monitor(threading.Thread):
    def __init__(self, pid, interval=0.02):
        super().__init__(daemon=True)
        self.pid = pid
        self.interval = interval
        self.stop_ev = threading.Event()
        self.samples = 0
        self.peak_all_memfd = 0
        self.peak_ingress = 0
        self.peak_shmem = None
        self.start_shmem = None
        self.peak_hugepages = None
        self.seen_memfd_names = set()

    def run(self):
        while not self.stop_ev.is_set():
            self.sample()
            self.stop_ev.wait(self.interval)
        self.sample()

    def sample(self):
        self.samples += 1
        try:
            fds = os.listdir(f"/proc/{self.pid}/fd")
        except OSError:
            fds = []
        seen_inodes = {}
        for fd in fds:
            try:
                link = os.readlink(f"/proc/{self.pid}/fd/{fd}")
            except OSError:
                continue
            if "memfd:" not in link:
                continue
            try:
                st = os.stat(f"/proc/{self.pid}/fd/{fd}")
            except OSError:
                continue
            name = link.split("memfd:", 1)[1].split(" (", 1)[0]
            self.seen_memfd_names.add(name)
            key = (st.st_dev, st.st_ino)
            seen_inodes[key] = (name, st.st_blocks * 512)
        total = sum(v[1] for v in seen_inodes.values())
        ingress = sum(v[1] for v in seen_inodes.values()
                      if "forkrun_ingress" in v[0])
        self.peak_all_memfd = max(self.peak_all_memfd, total)
        self.peak_ingress = max(self.peak_ingress, ingress)
        try:
            for line in open("/proc/meminfo"):
                if line.startswith("Shmem:"):
                    v = int(line.split()[1]) * 1024
                    if self.start_shmem is None:
                        self.start_shmem = v
                    self.peak_shmem = max(self.peak_shmem or 0, v)
                elif line.startswith("ShmemPmdMapped:"):
                    v = int(line.split()[1]) * 1024
                    self.peak_hugepages = max(self.peak_hugepages or 0, v)
        except OSError:
            pass


def _validate(case, out_path, report_path, rc, stdout, rc_err=""):
    errs = []
    if rc != 0:
        errs.append(f"rc={rc}")
    rep = {}
    if os.path.exists(report_path):
        try:
            rep = read_json(report_path)
        except Exception as e:  # noqa: BLE001
            errs.append(f"bad_report:{e}")
    else:
        errs.append("missing_report")
    exp = case["expected"]
    for k, v in exp["report"].items():
        if rep.get(k) != v:
            errs.append(f"report.{k}={rep.get(k)!r}!=expected {v!r}")
    out_bytes = os.path.getsize(out_path) if os.path.exists(out_path) else None
    out_hash = None
    if out_bytes is None:
        errs.append("missing_output")
    else:
        if out_bytes != exp["output_bytes"]:
            errs.append(f"output_bytes={out_bytes}!={exp['output_bytes']}")
        out_hash = hash_xxh3(out_path)
        if out_hash != exp["output_xxh3_128"]:
            errs.append(f"output_hash={out_hash}!={exp['output_xxh3_128']}")
    g8_map = [int(x) for x in re.findall(r"G8_MAP_NS=(\d+)", stdout or "")]
    map_only = [int(x) for x in re.findall(r"FALLOW_MAP_ONLY_NS=(\d+)", stdout or "")]
    join = [int(x) for x in re.findall(r"FALLOW_JOIN_NS=(\d+)", stdout or "")]
    return {
        "valid": not errs,
        "errors": errs,
        "output_bytes": out_bytes,
        "output_hash": out_hash,
        "report": rep,
        "g8_map_ns": g8_map,
        "map_only_ns": map_only,
        "join_ns": join,
    }


def run_one(repo, case, spec, policy, telemetry, *, perf_mode=None,
            perf_args=None, perf_out=None, artifact_dir=None,
            scratch_root="/tmp/opencode/fallow-scratch", label="",
            index=0):
    repo = Path(repo)
    g8 = load_g8(repo)
    cell = case["_cell"]
    artifact_dir = Path(artifact_dir) if artifact_dir else None
    scratch_root = Path(scratch_root)
    scratch_root.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix=f"{case['name']}-{policy}-", dir=str(scratch_root)))
    drivers = scratch / "drivers"
    drivers.mkdir()
    plugins = {}
    if cell.get("payload_kind") in ("plugin", "plugin_cleanroom"):
        pdir = (artifact_dir or scratch) / "plugins"
        pdir.mkdir(parents=True, exist_ok=True)
        plugins = g8.build_plugins([cell], str(artifact_dir or scratch))
    out_path = scratch / "out.bin"
    report_path = scratch / "report.json"
    pidf = scratch / "ingest.pid"
    argv, env = g8.py_command(
        cell, str(case["_fixture_path"]), str(out_path), str(pidf),
        str(drivers), plugins, str(report_path),
        pipe_input=bool(case["pipe_input"]))
    # patch driver copy for map-only vs join split (source template unchanged)
    drv = Path(argv[-1])
    src = drv.read_text()
    new_src, n_patched = patch_driver_split(src)
    if n_patched:
        drv.write_text(new_src)
    env = dict(env)
    tmp = scratch / "tmp"
    tmp.mkdir()
    env["TMPDIR"] = str(tmp)
    for k in ("FORKRUN_CLEANROOM", "FORKRUN_CLEANROOM_NUMA",
              "FORKRUN_NUMA_BLIND", "FORKRUN_NUMA_INGEST_ZC",
              "FORKRUN_NUMA_INGEST", "FORKRUN_NUMA_INGEST_NODES",
              "FORKRUN_NUMA_INGEST_CLAIM", "FORKRUN_NUMA_INGEST_REPORT",
              "FORKRUN_FALLOW_QUANTUM", "FORKRUN_FALLOW_TELEMETRY",
              "LD_PRELOAD"):
        env.pop(k, None)
    env["FORKRUN_NUMA_INGEST_REPORT"] = str(report_path)
    if policy != "baseline":
        env["FORKRUN_FALLOW_QUANTUM"] = policy
    tel_path = None
    if telemetry:
        tel_dir = artifact_dir or scratch
        tel_dir.mkdir(parents=True, exist_ok=True)
        tel_path = Path(tel_dir) / f"telemetry-{label or 'run'}-{index}.json"
        try:
            tel_path.unlink()
        except OSError:
            pass
        env["FORKRUN_FALLOW_TELEMETRY"] = str(tel_path)
    cmd = list(argv)
    if perf_mode == "stat":
        pfx = perf_args or ["stat", "-r", "5", "-e", SELECTED_EVENTS, "--"]
        cmd = [PERF] + pfx + argv
    elif perf_mode == "record":
        cmd = [PERF, "record", "-F", "99", "-e", "cycles",
               "--call-graph", "dwarf,16384", "--inherit",
               "-o", str(perf_out), "--"] + argv
    thp_before = thp_snapshot()
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, cwd=str(repo), env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True)
    mon = Monitor(proc.pid)
    mon.start()
    stdout, stderr = proc.communicate(timeout=600)
    wall = time.monotonic() - t0
    mon.stop_ev.set()
    mon.join(timeout=5)
    thp_after = thp_snapshot()
    rc = proc.returncode
    val = _validate(case, out_path, report_path, rc,
                    stdout, stderr)
    tel = None
    if tel_path is not None and tel_path.exists():
        try:
            tel = read_json(tel_path)
        except Exception as e:  # noqa: BLE001
            val["errors"].append(f"bad_telemetry:{e}")
            val["valid"] = False
    if artifact_dir:
        adir = Path(artifact_dir)
        (adir / "logs").mkdir(parents=True, exist_ok=True)
        (adir / "logs" / f"{label or 'run'}-{index}.stdout").write_text(stdout)
        (adir / "logs" / f"{label or 'run'}-{index}.stderr").write_text(stderr)
        shutil.copy(drv, adir / "logs" / f"{label or 'run'}-{index}.driver.py")
        if os.path.exists(report_path):
            shutil.copy(report_path, adir / "logs" /
                        f"{label or 'run'}-{index}.report.json")
    try:
        if os.path.exists(out_path):
            out_path.unlink()
    except OSError:
        pass
    shutil.rmtree(scratch, ignore_errors=True)
    rec = {
        "case": case["name"],
        "policy": policy,
        "telemetry_enabled": bool(telemetry),
        "label": label,
        "index": index,
        "repo": str(repo),
        "source_head": subprocess.check_output(
            ["git", "-C", str(repo), "rev-parse", "HEAD"],
            text=True).strip(),
        "command": cmd,
        "env_subset": {k: env[k] for k in sorted(env)
                       if k.startswith("FORKRUN_FALLOW_")
                       or k in ("TMPDIR", "FORKRUN_NUMA_INGEST_REPORT")},
        "rc": rc,
        "wall_s": round(wall, 6),
        "perf_mode": perf_mode,
        "perf_data": str(perf_out) if perf_out else None,
        "stdout_tail": stdout[-1500:],
        "stderr_tail": stderr[-1500:],
        "telemetry": tel,
        "telemetry_path": str(tel_path) if tel_path else None,
        "thp_delta": thp_delta(thp_before, thp_after),
        "thp_before": {k: thp_before[k] for k in ("sysfs", "vmstat", "meminfo")},
        "monitor": {
            "samples": mon.samples,
            "peak_all_memfd_bytes": mon.peak_all_memfd,
            "peak_ingress_memfd_bytes": mon.peak_ingress,
            "peak_shmem_global_bytes": mon.peak_shmem,
            "shmem_global_delta_peak": (
                (mon.peak_shmem - mon.start_shmem)
                if mon.peak_shmem and mon.start_shmem else None),
            "peak_shmem_pmdmapped_bytes": mon.peak_hugepages,
            "memfd_names": sorted(mon.seen_memfd_names),
        },
        **val,
    }
    return rec


def append_jsonl(path, rec):
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    with open(path, "a") as fh:
        fh.write(json.dumps(rec) + "\n")


def cmd_run(args):
    spec = spec_load()
    case = load_case(spec, args.case, args.repo)
    out = args.raw_out or str(HERE / "results" / "raw.jsonl")
    Path(out).parent.mkdir(parents=True, exist_ok=True)
    if args.truncate and os.path.exists(out):
        os.unlink(out)
    for rep in range(args.reps):
        adir = Path(args.artifacts_root) / args.case / args.policy / f"run-{rep}"
        rec = run_one(args.repo, case, spec, args.policy,
                      args.telemetry == "on", artifact_dir=adir,
                      scratch_root=args.scratch_root,
                      label=args.label or args.policy, index=rep)
        append_jsonl(out, rec)
        print(f"[{args.case}] policy={args.policy} tel={args.telemetry} "
              f"r{rep} valid={rec['valid']} wall={rec['wall_s']:.3f}s "
              f"map_ms={[round(x/1e6,1) for x in rec['g8_map_ns']]} "
              f"ingress_peak_MB={rec['monitor']['peak_ingress_memfd_bytes']/1e6:.1f} "
              f"{rec['errors'][:2]}", flush=True)
        if not rec["valid"]:
            return 2
    return 0


def cmd_matrix(args):
    spec = spec_load()
    cases = args.cases.split(",") if args.cases else ["primary-discard-n4-w14"]
    policies = args.policies.split(",") if args.policies else ["4K", "2M", "4M", "8M"]
    tels = ["off", "on"] if args.telemetry == "both" else [args.telemetry]
    out = args.raw_out or str(HERE / "results" / "matrix.jsonl")
    Path(out).parent.mkdir(parents=True, exist_ok=True)
    if args.truncate and os.path.exists(out):
        os.unlink(out)
    for cn in cases:
        case = load_case(spec, cn, args.repo)
        for rep in range(args.reps):
            for tel in tels:
                order = policies[rep % len(policies):] + policies[:rep % len(policies)]
                for pol in order:
                    label = f"{cn}-{pol}-tel{tel}"
                    adir = (Path(args.artifacts_root) / "matrix" / cn /
                            f"tel-{tel}" / pol / f"run-{rep}")
                    rec = run_one(args.repo, case, spec, pol, tel == "on",
                                  artifact_dir=adir,
                                  scratch_root=args.scratch_root,
                                  label=label, index=rep)
                    append_jsonl(out, rec)
                    print(f"[matrix] {cn} {pol} tel={tel} r{rep} "
                          f"valid={rec['valid']} wall={rec['wall_s']:.3f}s "
                          f"map_ms={[round(x/1e6,1) for x in rec['g8_map_ns']]} "
                          f"{rec['errors'][:2]}", flush=True)
                    if not rec["valid"]:
                        return 2
    return 0


def cmd_stat(args):
    spec = spec_load()
    case = load_case(spec, args.case, args.repo)
    out = args.raw_out or str(HERE / "results" / "stat.jsonl")
    Path(out).parent.mkdir(parents=True, exist_ok=True)
    if args.truncate and os.path.exists(out):
        os.unlink(out)
    pfx = (["stat", "-d", "-r", str(args.repeat), "--"] if args.stat_mode == "d"
           else ["stat", "-r", str(args.repeat), "-e",
                 args.events or SELECTED_EVENTS, "--"])
    adir = Path(args.artifacts_root) / "stat" / args.case / args.policy / args.stat_mode
    rec = run_one(args.repo, case, spec, args.policy, False,
                  perf_mode="stat", perf_args=pfx,
                  artifact_dir=adir, scratch_root=args.scratch_root,
                  label=args.stat_mode, index=0)
    rec["perf_stat_log"] = str(adir / "logs" / f"{args.stat_mode}-0.stderr")
    rec["perf_stat_stdout"] = str(adir / "logs" / f"{args.stat_mode}-0.stdout")
    append_jsonl(out, rec)
    print(f"[stat-{args.stat_mode}] {args.case} {args.policy} "
          f"valid={rec['valid']} wall={rec['wall_s']:.2f}s "
          f"map_ms={[round(x/1e6,1) for x in rec['g8_map_ns']]} {rec['errors']}",
          flush=True)
    return 0 if rec["valid"] else 2


def fold_perfdata(perfdata, artifact_dir, svg_path, title):
    artifact_dir = Path(artifact_dir)
    artifact_dir.mkdir(parents=True, exist_ok=True)
    perfdata = Path(perfdata)
    svg_path = Path(svg_path)
    svg_path.parent.mkdir(parents=True, exist_ok=True)
    p = subprocess.run(
        [PERF, "script", "-i", str(perfdata), "-F",
         "comm,pid,tid,time,event,ip,sym,dso"],
        capture_output=True, text=True, timeout=600)
    (artifact_dir / "perf-script.stderr").write_text(p.stderr)
    if p.returncode != 0:
        raise SystemExit(f"perf script failed: {p.stderr[-800:]}")
    script = artifact_dir / "perf.script"
    script.write_text(p.stdout)
    folded = artifact_dir / "stacks.folded"
    with open(script, "rb") as i, open(folded, "wb") as o:
        p2 = subprocess.run([str(STACKCOLLAPSE)], stdin=i, stdout=o,
                            stderr=subprocess.PIPE, timeout=600)
    if p2.returncode != 0:
        raise SystemExit(f"stackcollapse failed: {p2.stderr[-800:]}")
    with open(folded, "rb") as i, open(svg_path, "wb") as o:
        p3 = subprocess.run([str(FLAMEGRAPH), "--title", title,
                             "--countname", "samples"],
                            stdin=i, stdout=o, stderr=subprocess.PIPE,
                            timeout=600)
    if p3.returncode != 0:
        raise SystemExit(f"flamegraph failed: {p3.stderr[-800:]}")
    return {"perf_script": str(script), "stacks_folded": str(folded),
            "svg": str(svg_path)}


def aggregate_folded(paths, out_path):
    counts = {}
    for p in paths:
        for line in open(p, errors="replace"):
            line = line.rstrip("\n")
            if not line:
                continue
            try:
                stack, cnt = line.rsplit(" ", 1)
                cnt = int(cnt)
            except ValueError:
                continue
            counts[stack] = counts.get(stack, 0) + cnt
    with open(out_path, "w") as fh:
        for stack, cnt in sorted(counts.items()):
            fh.write(f"{stack} {cnt}\n")
    return out_path


def cmd_record(args):
    spec = spec_load()
    case = load_case(spec, args.case, args.repo)
    out = args.raw_out or str(HERE / "results" / "record.jsonl")
    Path(out).parent.mkdir(parents=True, exist_ok=True)
    if args.truncate and os.path.exists(out):
        os.unlink(out)
    folded_paths = []
    for rep in range(args.reps):
        adir = Path(args.artifacts_root) / "perf" / args.case / args.policy / f"rec-{rep}"
        adir.mkdir(parents=True, exist_ok=True)
        perfdata = adir / "perf.data"
        try:
            perfdata.unlink()
        except OSError:
            pass
        rec = run_one(args.repo, case, spec, args.policy, False,
                      perf_mode="record", perf_out=perfdata,
                      artifact_dir=adir, scratch_root=args.scratch_root,
                      label=f"rec-{args.case}-{args.policy}", index=rep)
        append_jsonl(out, rec)
        print(f"[record] {args.case} {args.policy} r{rep} "
              f"valid={rec['valid']} wall={rec['wall_s']:.2f}s "
              f"map_ms={[round(x/1e6,1) for x in rec['g8_map_ns']]} "
              f"data={perfdata.stat().st_size if perfdata.exists() else 0}B "
              f"{rec['errors']}", flush=True)
        if not rec["valid"]:
            return 2
        # per-rep fold + report
        try:
            fold_perfdata(perfdata, adir,
                          Path(args.svgs_dir) / f"{args.case}-{args.policy}-r{rep}.cpu.svg",
                          f"{args.case} {args.policy} rep{rep} — native CPU samples")
        except SystemExit as e:
            print("[record] fold error:", e, flush=True)
            return 2
        p = subprocess.run(
            [PERF, "report", "-i", str(perfdata), "--stdio", "--sort",
             "comm,pid,dso,symbol", "--no-children", "--percent-limit", "0.5"],
            capture_output=True, text=True, timeout=600)
        Path(args.reports_dir).mkdir(parents=True, exist_ok=True)
        (Path(args.reports_dir) /
         f"{args.case}-{args.policy}-r{rep}.self.txt").write_text(p.stdout)
        folded_paths.append(str(adir / "stacks.folded"))
    if folded_paths:
        agg = Path(args.artifacts_root) / "perf" / args.case / args.policy / "aggregate.folded"
        aggregate_folded(folded_paths, agg)
        svg = Path(args.svgs_dir) / f"{args.case}-{args.policy}.cpu.svg"
        with open(agg, "rb") as i, open(svg, "wb") as o:
            p = subprocess.run(
                [str(FLAMEGRAPH), "--title",
                 f"{args.case} {args.policy} (aggregate {args.reps} reps) — native CPU samples",
                 "--countname", "samples"],
                stdin=i, stdout=o, stderr=subprocess.PIPE, timeout=600)
        if p.returncode != 0:
            print("[record] aggregate flamegraph failed", flush=True)
            return 2
        print(f"[aggregate] {args.case} {args.policy} -> {svg}", flush=True)
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--artifacts-root",
                    default="/home/anthony/forkrun-fallow-2m-artifacts/04c912de")
    ap.add_argument("--scratch-root", default="/tmp/opencode/fallow-scratch")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("run")
    p.add_argument("--repo", required=True)
    p.add_argument("--case", required=True)
    p.add_argument("--policy", default="4K",
                   choices=POLICIES)
    p.add_argument("--telemetry", default="off", choices=("off", "on"))
    p.add_argument("--reps", type=int, default=1)
    p.add_argument("--raw-out", default=None)
    p.add_argument("--label", default=None)
    p.add_argument("--truncate", action="store_true")

    p = sub.add_parser("matrix")
    p.add_argument("--repo", required=True)
    p.add_argument("--cases", default=None)
    p.add_argument("--policies", default="4K,2M,4M,8M")
    p.add_argument("--telemetry", default="both", choices=("off", "on", "both"))
    p.add_argument("--reps", type=int, default=5)
    p.add_argument("--raw-out", default=None)
    p.add_argument("--truncate", action="store_true")

    p = sub.add_parser("stat")
    p.add_argument("--repo", required=True)
    p.add_argument("--case", required=True)
    p.add_argument("--policy", default="4K", choices=POLICIES)
    p.add_argument("--repeat", type=int, default=5)
    p.add_argument("--stat-mode", default="selected", choices=("selected", "d"))
    p.add_argument("--events", default=None)
    p.add_argument("--raw-out", default=None)
    p.add_argument("--truncate", action="store_true")

    p = sub.add_parser("record")
    p.add_argument("--repo", required=True)
    p.add_argument("--case", required=True)
    p.add_argument("--policy", default="4K", choices=POLICIES)
    p.add_argument("--reps", type=int, default=3)
    p.add_argument("--svgs-dir", default=str(HERE / "svgs"))
    p.add_argument("--reports-dir", default=str(HERE / "perf-reports"))
    p.add_argument("--raw-out", default=None)
    p.add_argument("--truncate", action="store_true")
    args = ap.parse_args()
    if args.cmd == "run":
        return cmd_run(args)
    if args.cmd == "matrix":
        return cmd_matrix(args)
    if args.cmd == "stat":
        return cmd_stat(args)
    if args.cmd == "record":
        return cmd_record(args)
    return 1


if __name__ == "__main__":
    sys.exit(main())
