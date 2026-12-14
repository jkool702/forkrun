#!/usr/bin/env python3
"""Pipe-input DZC matrix dry-run (rental-prep follow-up).

Why separate from the file-input matrix: copy_file_range does not
apply to pipes, and double-splice from one source by many
processes is kernel-pathological (project history).  The pipe
path is therefore a *different* zero-copy shape: turn-held
serialized double-splice (pipe -> executor pipe -> memfd), one
kernel copy instead of read->staging->pwrite's two user copies.

This script runs the full factorial
  placement {aware, blind} x transfer {read, splice(zc)}
  x nodes {@2, @4} x workers {14, 28}
on discard payload over an os.pipe fed by a producer thread from
a regular file, interleaved in rotated order with cooldowns.
Per-run attestation (transfer rung, pipe chunk count) is read
from the DPL report.  Output: one JSON line per run on stdout
plus a median table on stderr; full records also written to
--out JSON when given.

Usage:
  python3 run_pipe_dzc_matrix.py --corpus /path/file.bin \
      [--reps 3] [--seed 42] [--out results.json]
"""
import argparse
import json
import os
import statistics
import sys
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "python"))


def _discard(b):
    return None


def run_once(data, nodes, workers, blind, zc, report_path):
    import forkrun
    rfd, wfd = os.pipe()
    try:
        import fcntl
        fcntl.fcntl(wfd, 1031, 1048576)  # F_SETPIPE_SZ: 64KiB default throttles splice loops
    except Exception:
        pass

    def feed():
        mv = memoryview(data)
        try:
            while mv:
                n = os.write(wfd, mv[:1 << 20])
                mv = mv[n:]
        except BrokenPipeError:
            pass
        finally:
            os.close(wfd)

    th = threading.Thread(target=feed)
    th.start()
    os.environ["FORKRUN_NUMA_INGEST_REPORT"] = report_path
    kw = dict(nodes=nodes, workers=workers, order="index", dpl=True,
              dpl_q="2097152", dpl_zero_copy=zc)
    if blind:
        kw["dpl_numa_blind"] = True
    t0 = time.perf_counter()
    try:
        forkrun.map(_discard, rfd, **kw)
        dt = time.perf_counter() - t0
        ok = True
    except BaseException as exc:
        dt = time.perf_counter() - t0
        ok = False
        print(f"RUN FAILED nodes={nodes} w={workers} blind={blind} "
              f"zc={zc}: {exc!r}", file=sys.stderr)
    finally:
        th.join(timeout=60)
        os.close(rfd)
    rep = {}
    try:
        rep = json.load(open(report_path))
    except Exception:
        pass
    return {
        "nodes": nodes, "workers": workers, "blind": blind, "zc": zc,
        "seconds": round(dt, 3), "mb_per_s": len(data) / dt / 1e6,
        "ok": ok, "transfer": rep.get("transfer"),
        "zc_pipe_chunks": rep.get("zc_pipe_chunks"),
        "zc_fallbacks": rep.get("zc_fallbacks"),
        "total_claims": rep.get("total_claims"),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", required=True)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--out", default=None)
    ap.add_argument("--cooldown-s", type=float, default=2.0)
    args = ap.parse_args()

    import random
    data = open(args.corpus, "rb").read()
    report_path = "/tmp/opencode/pipe-dzc-report.json"
    combos = [(n, w, b, z) for n in ("@2", "@4") for w in (14, 28)
              for b in (False, True) for z in (False, True)]
    rng = random.Random(args.seed)
    records = []
    for rep in range(args.reps):
        order = combos[:]
        rng.shuffle(order)
        for (nodes, w, blind, zc) in order:
            r = run_once(data, nodes, w, blind, zc, report_path)
            r["rep"] = rep
            records.append(r)
            print(json.dumps(r), flush=True)
            time.sleep(args.cooldown_s)

    def med(rows):
        v = [r["mb_per_s"] for r in rows if r["ok"]]
        return round(statistics.median(v)) if v else None

    print("\nnodes workers  aware   aware+zc  blind  blind+zc",
          file=sys.stderr)
    for n in ("@2", "@4"):
        for w in (14, 28):
            cells = []
            for blind in (False, True):
                for zc in (False, True):
                    rows = [r for r in records if r["nodes"] == n
                            and r["workers"] == w and r["blind"] == blind
                            and r["zc"] == zc]
                    cells.append(med(rows))
            print(f"{n:<6}{w:<8}{cells[0]:>7} {cells[1]:>9} "
                  f"{cells[2]:>7} {cells[3]:>9}", file=sys.stderr)
    if args.out:
        with open(args.out, "w") as fh:
            json.dump(records, fh, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
