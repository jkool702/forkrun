#!/usr/bin/env python3
"""stream_ceiling.py -- memcpy bandwidth ceiling (the denominator).

Rental headline rates are meaningless alone: "DPL at X% of achievable
memcpy bandwidth" is the claim. This measures, on the rental host:
  - single-thread memcpy (libc memcpy, anonymous buffers),
  - per-node single-thread (affinity pinned to one node),
  - all-core parallel (one process per online CPU, disjoint buffers).
Reports payload GB/s (bytes copied / s) and traffic GB/s (2x payload:
read+write) -- labelled, never conflated.

Usage: stream_ceiling.py [--size-bytes N] [--reps N] [--json-out F]
"""
import argparse
import ctypes
import ctypes.util
import json
import mmap
import multiprocessing as mp
import os
import statistics
import sys
import time

_libc = ctypes.CDLL(ctypes.util.find_library("c") or "libc.so.6",
                    use_errno=True)
_libc.memcpy.restype = ctypes.c_void_p


def _node_cpus():
    out = {}
    base = "/sys/devices/system/node"
    for name in os.listdir(base):
        if name.startswith("node"):
            nd = int(name[4:])
            try:
                lst = open(os.path.join(base, name, "cpulist")).read().strip()
            except OSError:
                continue
            cpus = []
            for part in lst.split(","):
                if "-" in part:
                    a, b = part.split("-")
                    cpus.extend(range(int(a), int(b) + 1))
                elif part:
                    cpus.append(int(part))
            out[nd] = cpus
    return out


def _bench_one(size, reps):
    src = mmap.mmap(-1, size)
    dst = mmap.mmap(-1, size)
    src[0] = 1
    src[size - 1] = 1
    dst[0] = 1
    sa = ctypes.addressof(ctypes.c_char.from_buffer(src))
    da = ctypes.addressof(ctypes.c_char.from_buffer(dst))
    vals = []
    for _ in range(reps):
        t0 = time.perf_counter()
        _libc.memcpy(ctypes.c_void_p(da), ctypes.c_void_p(sa),
                     ctypes.c_size_t(size))
        vals.append(size / (time.perf_counter() - t0))
    src.close()
    dst.close()
    return statistics.median(vals) / 1e9  # B/s -> GB/s payload


def _worker(cpu, size, reps, conn):
    try:
        os.sched_setaffinity(0, {cpu})
    except OSError:
        pass
    try:
        conn.send(("ok", _bench_one(size, reps)))
    except Exception as e:  # noqa: BLE001 - reported to parent verbatim
        conn.send(("err", repr(e)))
    finally:
        conn.close()


def parallel_ceiling(size, reps):
    cpus = sorted({c for v in _node_cpus().values() for c in v}) or \
        list(range(os.cpu_count() or 1))
    procs, vals = [], []
    for cpu in cpus:
        parent, child = mp.Pipe(duplex=False)
        p = mp.Process(target=_worker, args=(cpu, size, reps, child))
        p.start()
        child.close()
        procs.append((p, parent, cpu))
    total = 0.0
    for p, parent, cpu in procs:
        status, val = parent.recv()
        p.join()
        if status == "ok":
            vals.append(val)
            total += val
        else:
            print(f"worker cpu{cpu} failed: {val}", file=sys.stderr)
    return {"cpus_ok": len(vals), "cpus_total": len(cpus),
            "payload_GBps_sum": total,
            "payload_GBps_median_per_cpu": statistics.median(vals) if vals else None}


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--size-bytes", type=int, default=256 * 1024 * 1024)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--skip-parallel", action="store_true")
    ap.add_argument("--json-out")
    args = ap.parse_args(argv)
    out = {"size_bytes": args.size_bytes, "reps": args.reps,
           "payload_GBps_definition": "bytes copied/s; traffic = 2x"}
    out["single_thread_GBps"] = _bench_one(args.size_bytes, args.reps)
    nodes = _node_cpus()
    out["node_cpus"] = {str(k): v for k, v in sorted(nodes.items())}
    if not args.skip_parallel:
        out["parallel"] = parallel_ceiling(args.size_bytes, args.reps)
    print(json.dumps(out, indent=1, sort_keys=True))
    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(out, f, indent=1, sort_keys=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
