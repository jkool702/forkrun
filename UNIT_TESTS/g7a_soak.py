#!/usr/bin/env python3
"""G7A soak: run the Python queue-only companion N times via the G6
controller, each from a clean fixture state, stopping at the first
failure (preserved workdir incl. failure-diagnostics.json).

Usage:
  g7a_soak.py --runs 100 --root DIR --py-lib PATH [--repo PATH]
              [--per-run-timeout 150] [--frontend python-locked]

Exit 0 iff every run passes AND no leaked driver/controller processes
remain after any run. A timeout is a failure, never a pass.
"""
import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
CONTROLLER = os.path.join(HERE, "g6_controller.py")


def leaked(workdir):
    out = []
    for n in os.listdir("/proc"):
        if not n.isdigit():
            continue
        try:
            cmd = open(f"/proc/{n}/cmdline", "rb").read()
        except OSError:
            continue
        if workdir.encode() in cmd and b"g6_controller" not in cmd:
            out.append(int(n))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, required=True)
    ap.add_argument("--root", required=True)
    ap.add_argument("--py-lib", required=True)
    ap.add_argument("--repo", default=os.path.dirname(HERE))
    ap.add_argument("--frontend", default="python-locked")
    ap.add_argument("--per-run-timeout", type=int, default=150)
    args = ap.parse_args()
    os.makedirs(args.root, exist_ok=True)
    summary = {"runs_target": args.runs, "results": [], "pass": False}
    for i in range(1, args.runs + 1):
        wd = os.path.join(args.root, f"run-{i:03d}")
        if os.path.exists(wd):
            print(f"soak: {wd} exists; refusing to reuse (fresh root required)",
                  flush=True)
            return 2
        os.makedirs(wd)
        result = os.path.join(wd, "result.json")
        argv = [sys.executable, CONTROLLER,
                "--workdir", wd, "--result", result,
                "--frontend", args.frontend, "--py-lib", args.py_lib,
                "--repo", args.repo, "--queue-kill",
                "--wait-timeout", "60"]
        t0 = time.monotonic()
        try:
            proc = subprocess.run(argv, timeout=args.per_run_timeout,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True)
            rc, out = proc.returncode, proc.stdout
        except subprocess.TimeoutExpired as e:
            rc, out = -9, (e.stdout or b"").decode(errors="replace") \
                if isinstance(e.stdout, bytes) else (e.stdout or "")
        dt = round(time.monotonic() - t0, 2)
        leak = leaked(wd)
        ok = rc == 0 and not leak
        entry = {"run": i, "rc": rc, "seconds": dt, "ok": ok,
                 "leaked_pids": leak}
        if os.path.isfile(result):
            try:
                entry["cell_pass"] = bool(json.load(open(result))["pass"])
            except Exception as e:
                entry["cell_pass"] = False
                entry["result_error"] = repr(e)
        entry["ok"] = ok and entry.get("cell_pass") is True
        summary["results"].append(entry)
        with open(os.path.join(args.root, "soak-summary.json"), "w") as f:
            json.dump(summary, f, indent=1)
        print(f"soak run {i}/{args.runs} rc={rc} {dt}s "
              f"pass={entry['cell_pass']} leaked={leak}", flush=True)
        if not entry["ok"]:
            print(f"soak STOPPED at run {i}; workdir preserved: {wd}",
                  flush=True)
            print(out[-3000:], flush=True)
            return 3
        # clean this run's fixture to bound disk use; keep result summary
        import shutil
        for name in ("trace.raw", "input.txt", "out.txt", "err.txt",
                     "driver.py", "driver.stdout"):
            p = os.path.join(wd, name)
            if os.path.exists(p):
                os.remove(p)
    summary["pass"] = True
    with open(os.path.join(args.root, "soak-summary.json"), "w") as f:
        json.dump(summary, f, indent=1)
    print(f"SOAK PASS {args.runs}/{args.runs}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
