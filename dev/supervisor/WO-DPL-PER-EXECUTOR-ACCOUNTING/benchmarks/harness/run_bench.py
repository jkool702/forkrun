#!/usr/bin/env python3
"""Serial paired benchmark runner for the DPL optimization work orders.

Arms are named worktree roots whose python/forkrun/libforkrun_python.so has
been built from the branch under test.  For each case/repetition the arm order
is alternated so host drift cancels out.  Raw per-run records are appended to
raw.jsonl immediately; a summary JSON and human-readable table are written at
the end.
"""
import argparse
import hashlib
import json
import os
import statistics
import subprocess
import sys
import time

try:
    import xxhash as _xxhash
except Exception:  # noqa: BLE001
    _xxhash = None

DRIVER = "/tmp/opencode/bench/dpl_driver.py"
FIXTURE_DIR_DEFAULT = "/dev/shm/g8-bench-inputs"
TMPL_TMP = "/tmp/opencode/tmp-bench"


def _new_digest():
    if _xxhash is not None:
        return _xxhash.xxh3_128(), "xxh3_128"
    return hashlib.sha256(), "sha256"


def expected_lines_digest(path, cache):
    """Digest of the full fixture: the benchmark payload returns each batch
    unchanged (and tolerates a truncated final line), so ordered map output
    must be byte-identical to the source file."""
    if path in cache:
        return cache[path]
    size = os.path.getsize(path)
    h, alg = _new_digest()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 22), b""):
            h.update(chunk)
    cache[path] = (h.hexdigest(), alg, size)
    return cache[path]


def run_driver(arm, workdir, case, outdir, rep, extra_env, digest):
    rpt = os.path.join(outdir, f"report-{arm}-{case['name']}-r{rep}.json")
    cmd = [
        sys.executable, DRIVER,
        "--workload", case["workload"],
        "--src", case["src"],
        "--nodes", str(case["nodes"]),
        "--workers", str(case["workers"]),
        "--q", str(case["q"]),
        "--order", case.get("order", "index"),
        "--report", rpt,
        "--label", f"{arm}:{case['name']}:r{rep}",
    ]
    if digest:
        cmd.append("--digest")
    env = dict(os.environ)
    env["PYTHONPATH"] = os.path.join(workdir, "python") + os.pathsep + env.get("PYTHONPATH", "")
    env["TMPDIR"] = TMPL_TMP
    for k in ("FORKRUN_CLEANROOM", "FORKRUN_CLEANROOM_NUMA",
              "FORKRUN_NUMA_BLIND", "FORKRUN_NUMA_INGEST_ZC",
              "FORKRUN_NUMA_INGEST", "FORKRUN_NUMA_INGEST_NODES",
              "FORKRUN_NUMA_INGEST_CLAIM", "FORKRUN_NUMA_INGEST_REPORT",
              "LD_PRELOAD"):
        env.pop(k, None)
    env.update(extra_env)
    t0 = time.monotonic()
    p = subprocess.run(cmd, cwd="/tmp/opencode/bench", env=env,
                       capture_output=True, text=True,
                       timeout=case.get("timeout_s", 600))
    wall = time.monotonic() - t0
    if p.returncode != 0:
        return {
            "ok": False, "error": f"rc={p.returncode}",
            "stderr_tail": p.stderr[-2000:], "stdout_tail": p.stdout[-2000:],
            "wall_s": wall,
        }
    try:
        rec = json.loads(p.stdout.strip().splitlines()[-1])
    except Exception as e:  # noqa: BLE001
        return {"ok": False, "error": f"bad-json: {e}",
                "stderr_tail": p.stderr[-2000:],
                "stdout_tail": p.stdout[-2000:], "wall_s": wall}
    rec["ok"] = True
    rec["wall_s"] = wall
    rec["arm"] = arm
    rec["case"] = case["name"]
    rec["rep"] = rep
    rec["cmd"] = cmd
    # Basic integrity checks
    why = []
    rep_data = rec.get("report") or {}
    if case["workload"] == "discard":
        if rep_data.get("failed") not in (0, False):
            why.append("failed")
        if rep_data.get("cancelled") not in (0, False):
            why.append("cancelled")
        src_size = os.path.getsize(case["src"])
        if rep_data.get("total_materialized") != src_size:
            why.append(f"materialized={rep_data.get('total_materialized')}!=size={src_size}")
        if rep_data.get("total_acquired") != src_size:
            why.append(f"acquired={rep_data.get('total_acquired')}!=size={src_size}")
    else:
        if rep_data.get("failed") not in (0, False):
            why.append("failed")
        if rep_data.get("cancelled") not in (0, False):
            why.append("cancelled")
        if digest:
            exp, exp_alg, prefix_len = expected_lines_digest(
                case["src"], case.get("_digest_cache", {}))
            if rec.get("digest") != exp or rec.get("digest_alg") != exp_alg:
                why.append(
                    f"digest_mismatch(got={rec.get('digest')}/{rec.get('digest_alg')} "
                    f"exp={exp}/{exp_alg} prefix={prefix_len})")
            elif rec.get("out_bytes") != prefix_len:
                why.append(f"out_bytes={rec.get('out_bytes')}!=prefix={prefix_len}")
    rec["verified"] = (len(why) == 0)
    rec["verify_why"] = why
    return rec


def summarize(records, cases, arms):
    out = {}
    for case in cases:
        cn = case["name"]
        cs = {}
        for arm in arms:
            vals = [r["elapsed_ns"] / 1e6 for r in records
                    if r.get("case") == cn and r.get("arm") == arm
                    and r.get("ok") and r.get("verified")]
            if not vals:
                cs[arm] = None
                continue
            med = statistics.median(vals)
            cs[arm] = {
                "n": len(vals),
                "runs_ms": [round(v, 3) for v in vals],
                "median_ms": round(med, 3),
                "min_ms": round(min(vals), 3),
                "max_ms": round(max(vals), 3),
                "spread_pct": round((max(vals) - min(vals)) / med * 100.0, 3) if med else None,
                "stdev_ms": round(statistics.pstdev(vals), 3) if len(vals) > 1 else 0.0,
            }
        if isinstance(arms, dict):
            arm_names = list(arms)
        else:
            arm_names = list(arms)
        base = next((a for a in arm_names if a == "baseline"), arm_names[0])
        if cs.get(base):
            bmed = cs[base]["median_ms"]
            for a in arm_names:
                if a == base or not cs.get(a):
                    continue
                cmed = cs[a]["median_ms"]
                cs[a]["ratio_vs_baseline"] = round(cmed / bmed, 4) if bmed else None
                cs[a]["delta_pct_vs_baseline"] = round((cmed - bmed) / bmed * 100.0, 3) if bmed else None
        out[cn] = cs
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--arm", action="append", required=True,
                    help="name=worktree_path")
    ap.add_argument("--cases-json", required=True)
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--warmup", type=int, default=1)
    ap.add_argument("--outdir", required=True)
    ap.add_argument("--fixture-dir", default=FIXTURE_DIR_DEFAULT)
    ap.add_argument("--extra-env", action="append", default=[],
                    help="KEY=VALUE applied to all arms")
    ap.add_argument("--arm-env", action="append", default=[],
                    help="arm:KEY=VALUE applied for that arm only")
    ap.add_argument("--no-digest", action="store_true")
    ap.add_argument("--reps-override", default="",
                    help="case=reps overrides, comma separated")
    a = ap.parse_args()

    arms = {}
    for spec in a.arm:
        name, path = spec.split("=", 1)
        arms[name] = path
    os.makedirs(a.outdir, exist_ok=True)
    os.makedirs(TMPL_TMP, exist_ok=True)

    cases = json.load(open(a.cases_json))
    for c in cases:
        c["src"] = os.path.join(a.fixture_dir, c["src"])
        c["_digest_cache"] = {}
    global_env = {}
    for spec in a.extra_env:
        k, v = spec.split("=", 1)
        global_env[k] = v
    arm_env = {}
    for spec in a.arm_env:
        arm, kv = spec.split(":", 1)
        k, v = kv.split("=", 1)
        arm_env.setdefault(arm, {})[k] = v
    reps_ov = {}
    for spec in a.reps_override.split(","):
        if "=" in spec:
            k, v = spec.split("=", 1)
            reps_ov[k.strip()] = int(v)

    raw_path = os.path.join(a.outdir, "raw.jsonl")
    meta = {
        "started": time.time(),
        "arms": arms,
        "cases": cases,
        "reps": a.reps,
        "warmup": a.warmup,
        "global_env": global_env,
        "arm_env": arm_env,
        "driver": DRIVER,
    }
    with open(os.path.join(a.outdir, "meta.json"), "w") as fh:
        json.dump(meta, fh, indent=2)

    arm_names = list(arms)
    records = []
    # Fixture digests once per fixture for non-discard workloads
    digest_cache = {}
    for c in cases:
        if c["workload"] != "discard" and not a.no_digest:
            d, alg, plen = expected_lines_digest(c["src"], digest_cache)
            print(f"[fixture] {c['src']} {alg}={d} complete_lines_bytes={plen}",
                  flush=True)
    with open(raw_path, "w") as rawfh:
        for ci, c in enumerate(cases):
            reps = reps_ov.get(c["name"], a.reps)
            env_by_arm = {arm: {**global_env, **arm_env.get(arm, {})}
                          for arm in arm_names}
            # warmup: one per arm, rotating order
            for wi in range(a.warmup):
                shift = wi % len(arm_names)
                order = arm_names[shift:] + arm_names[:shift]
                for arm in order:
                    r = run_driver(arm, arms[arm], c, a.outdir, f"w{wi}",
                                   env_by_arm[arm], not a.no_digest)
                    print(f"[warmup] {c['name']} {arm} ok={r.get('ok')} "
                          f"{r.get('elapsed_ns', 0)/1e6:.1f}ms "
                          f"ver={r.get('verified')}", flush=True)
                    if r.get("verify_why"):
                        print("  WHY:", r["verify_why"], flush=True)
            for rep in range(reps):
                shift = rep % len(arm_names)
                order = arm_names[shift:] + arm_names[:shift]
                for arm in order:
                    r = run_driver(arm, arms[arm], c, a.outdir, rep,
                                   env_by_arm[arm], not a.no_digest)
                    r["order_idx"] = order.index(arm)
                    records.append(r)
                    rawfh.write(json.dumps(r) + "\n")
                    rawfh.flush()
                    print(f"[run] {c['name']} {arm} r{rep} ok={r.get('ok')} "
                          f"{r.get('elapsed_ns', 0)/1e6:.1f}ms "
                          f"wall={r.get('wall_s', 0):.2f}s "
                          f"ver={r.get('verified')} {r.get('verify_why', '')}",
                          flush=True)
            # per-case interim summary
            summ = summarize(records, [c], arm_names)
            print(f"[summary] {c['name']}: {json.dumps(summ)}", flush=True)
    summary = summarize(records, cases, arm_names)
    with open(os.path.join(a.outdir, "summary.json"), "w") as fh:
        json.dump(summary, fh, indent=2)
    with open(os.path.join(a.outdir, "summary.md"), "w") as fh:
        fh.write("# Serial paired benchmark summary\n\n")
        fh.write(f"Arms: {arms}\n\n")
        for cn, cs in summary.items():
            fh.write(f"## {cn}\n\n")
            fh.write("| arm | n | median ms | min | max | spread % | stdev | vs baseline |\n")
            fh.write("|---|---:|---:|---:|---:|---:|---:|---:|\n")
            for arm, st in cs.items():
                if not st:
                    fh.write(f"| {arm} | 0 | - | - | - | - | - | - |\n")
                    continue
                delta = st.get("delta_pct_vs_baseline")
                dstr = f"{delta:+.3f}%" if delta is not None else "-"
                fh.write(f"| {arm} | {st['n']} | {st['median_ms']:.3f} | "
                         f"{st['min_ms']:.3f} | {st['max_ms']:.3f} | "
                         f"{st['spread_pct']:.2f} | {st['stdev_ms']:.3f} | {dstr} |\n")
            fh.write("\n")
    print(f"[done] raw={raw_path} summary={a.outdir}/summary.json", flush=True)
    bad = [r for r in records if r.get("ok") and not r.get("verified")]
    if bad:
        print(f"[WARN] {len(bad)} unverified runs", flush=True)
        sys.exit(2)


if __name__ == "__main__":
    main()
