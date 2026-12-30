#!/usr/bin/env python3
"""DPL benchmark driver for WO1/WO2/WO3 serial campaign.

Times only the forkrun.map() call plus its output consumption (matching the
G8 driver shape), then optionally hashes the output outside the timed region.
Writes one machine-readable JSON line to stdout.
"""
import argparse
import hashlib
import json
import os
import sys
import time

try:
    import xxhash as _xxhash
except Exception:  # noqa: BLE001
    _xxhash = None


def _new_digest():
    if _xxhash is not None:
        return _xxhash.xxh3_128(), "xxh3_128"
    return hashlib.sha256(), "sha256"


def _discard(batch):
    return None


def _json_work(batch):
    d = bytes(batch.data)
    s = 0
    for line in d.splitlines():
        if line.strip():
            try:
                o = json.loads(line)
                s += int(o.get("dur", 0))
            except (ValueError, TypeError, AttributeError):
                # benchmark fixtures may end with a truncated final line
                pass
    return d


def _upper(batch):
    return bytes(batch.data).upper()


PAYLOADS = {
    "discard": _discard,
    "json": _json_work,
    "upper": _upper,
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--workload", required=True, choices=sorted(PAYLOADS))
    ap.add_argument("--src", required=True)
    ap.add_argument("--nodes", required=True)
    ap.add_argument("--workers", type=int, required=True)
    ap.add_argument("--q", required=True)
    ap.add_argument("--order", default="index")
    ap.add_argument("--report", required=True)
    ap.add_argument("--digest", action="store_true")
    ap.add_argument("--label", default="")
    a = ap.parse_args()

    if os.path.exists(a.report):
        os.unlink(a.report)
    os.environ["FORKRUN_NUMA_INGEST_REPORT"] = a.report
    # Ensure no ambient mode / cleanroom toggles leak in.
    for k in ("FORKRUN_CLEANROOM", "FORKRUN_CLEANROOM_NUMA",
              "FORKRUN_NUMA_BLIND", "FORKRUN_NUMA_INGEST_ZC"):
        os.environ.pop(k, None)

    import forkrun
    lib = getattr(forkrun, "_bindings", None)
    so_path = os.path.join(os.path.dirname(forkrun.__file__),
                           "libforkrun_python.so")
    so_sha = None
    if os.path.exists(so_path):
        h = hashlib.sha256()
        with open(so_path, "rb") as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b""):
                h.update(chunk)
        so_sha = h.hexdigest()

    payload = PAYLOADS[a.workload]
    t0 = time.perf_counter_ns()
    out = forkrun.map(payload, a.src, nodes=a.nodes, workers=a.workers,
                      order=a.order, dpl=True, dpl_q=a.q)
    data = b"".join(bytes(x) for x in out)
    t1 = time.perf_counter_ns()

    digest = None
    digest_alg = None
    if a.digest:
        h, digest_alg = _new_digest()
        mv = memoryview(data)
        for off in range(0, len(mv), 1 << 20):
            h.update(mv[off:off + (1 << 20)])
        digest = h.hexdigest()

    rep = None
    if os.path.exists(a.report):
        try:
            with open(a.report) as fh:
                rep = json.load(fh)
        except Exception as e:  # noqa: BLE001
            rep = {"_parse_error": str(e)}

    rkeys = [
        "mode", "executor_count", "num_nodes", "Q", "total_claims",
        "total_acquired", "total_materialized", "total_write_failures",
        "cancelled", "failed", "placement_mode", "numa_blind",
        "zero_copy", "pread_only", "placement_degraded", "transfer",
        "zc_fallbacks", "max_read_ahead_claims", "attach_mode",
        "claim_base", "claim_origin",
    ]
    rsum = {k: rep.get(k) for k in rkeys} if isinstance(rep, dict) else None
    extra = {}
    if isinstance(rep, dict):
        for k in rep:
            if k not in rsum and k not in ("nodes", "placement_note"):
                extra[k] = rep[k]
    out = {
        "label": a.label,
        "workload": a.workload,
        "src": a.src,
        "nodes": a.nodes,
        "workers": a.workers,
        "q": a.q,
        "order": a.order,
        "elapsed_ns": t1 - t0,
        "out_bytes": len(data),
        "out_records": len(out),
        "digest": digest,
        "digest_alg": digest_alg,
        "forkrun_file": forkrun.__file__,
        "substrate_sha256": so_sha,
        "python": sys.version.split()[0],
        "loadavg": open("/proc/loadavg").read().strip(),
        "report": rsum,
        "report_extra": extra,
    }
    print(json.dumps(out), flush=True)


if __name__ == "__main__":
    main()
