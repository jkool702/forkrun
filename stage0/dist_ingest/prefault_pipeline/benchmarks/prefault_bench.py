#!/usr/bin/env python3
"""WO-NUMA-PIPELINED-MADV-POPULATE-WRITE-STAGE0 — reproducible Python
benchmark/campaign driver. Launches the standalone C prototype with data
supplied through ACTUAL stdin/pipe input. Compares modes A/B/C/D
(uma_direct / lazy / serial_madvise / pipeline_madvise) under IDENTICAL parameters +
deterministic input + arrival schedule. Preserves raw artifacts. No
performance-improvement threshold on fake NUMA. NOT production.
"""
import argparse, json, os, random, shlex, statistics, subprocess, sys, tempfile, time

MODES = ["uma_direct", "lazy", "serial_madvise", "pipeline_madvise"]
DEFAULT_MODES = list(MODES)
HERE = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.dirname(HERE)
BIN = os.path.join(PKG, "prefault_pipeline")


_PATTERN = bytes(range(256))   # reusable 256-byte pattern; NOT full-stream retention

def deterministic_bytes(total, pattern="counter"):
    """Deterministic byte i&0xff. C-level; no per-byte Python loop. NOT used by
    feeder; provided for callers. Bounded building block."""
    reps = (total + 255) // 256
    return (_PATTERN * reps)[:total]


def schedule_chunks(total, schedule, burst_size, gap_s, rng, continuous_chunk_size=None):
    """Yield (chunk_bytes, gap_before_s). Same schedule for all modes."""
    chunks = []
    if schedule == "continuous":
        # CORRECTIONS: continuous chunk size INDEPENDENT of burst_size; no intentional sleep
        csize = continuous_chunk_size if continuous_chunk_size else (burst_size or total)
        off = 0
        while off < total:
            b = min(csize, total - off)
            chunks.append((b, 0.0)); off += b
    elif schedule == "burst-gap":
        off = 0
        while off < total:
            b = min(burst_size, total - off)
            chunks.append((b, gap_s)); off += b
    elif schedule == "bursty-variable":
        off = 0
        while off < total:
            b = min(max(1, int(rng.uniform(1, max(1, burst_size)))), total - off)
            g = rng.uniform(0.0, gap_s)
            chunks.append((b, g)); off += b
    else:
        raise ValueError("unknown schedule %r" % schedule)
    return chunks


def _det_chunk(off, n):
    """byte[global_offset+i] == ((off+i)&0xff). Bounded C-level pattern;
       no per-byte Python loop; supports arbitrary offset/len incl. unaligned;
       memory ~ n + 256. byte chunk == global oracle."""
    if n <= 0:
        return b""
    shift = off & 255
    reps = (shift + n + 255) // 256
    blob = _PATTERN * reps
    return blob[shift:shift + n]


def feed_stdin(proc, total, chunks):
    """Stream actual stdin/pipe with schedule; bounded memory; identical across
       modes. PRODUCER TIMING separated (CORRECTIONS):
         total_bytes, num_chunks,
         intended_sleep_ns (scheduled gap), actual_sleep_ns (measured sleep),
         chunk_generation_ns (_det_chunk), write_flush_elapsed_ns (write+flush;
           write_flush_elapsed_ns may include pipe blocking, Python overhead, kernel copy; NOT isolated backpressure),
         total_feeder_ns, per-chunk write_start_ns/write_completion_ns (for inter-chunk),
         broken_pipe_count (BrokenPipeError ONLY; NOT a backpressure measurement).
       Generation time is NOT attributed to scheduled sleep."""
    broken_pipe_count = 0
    off = 0
    num_chunks = 0
    total_bytes = 0
    intended_sleep_ns = int(sum(max(0.0, gap) for (_b, gap) in chunks) * 1_000_000_000)
    actual_sleep_ns = 0
    chunk_generation_ns = 0
    write_flush_elapsed_ns = 0
    per_chunk = []
    t_feeder0 = time.monotonic_ns()
    for (b, gap) in chunks:
        if gap > 0:
            s0 = time.monotonic_ns(); time.sleep(gap); s1 = time.monotonic_ns(); actual_sleep_ns += (s1 - s0)
        g0 = time.monotonic_ns(); chunk = _det_chunk(off, b); g1 = time.monotonic_ns(); chunk_generation_ns += (g1 - g0)
        off += b; total_bytes += b; num_chunks += 1
        ws = time.monotonic_ns()
        try:
            proc.stdin.write(chunk); proc.stdin.flush(); wc = time.monotonic_ns(); write_flush_elapsed_ns += (wc - ws)
        except BrokenPipeError:
            wc = time.monotonic_ns(); write_flush_elapsed_ns += (wc - ws); broken_pipe_count += 1
            per_chunk.append({"write_start_ns": ws, "write_completion_ns": wc, "intended_gap_ns": int(gap * 1_000_000_000),
                              "gen_ns": g1 - g0, "write_flush_ns": wc - ws, "broken_pipe": True}); break
        per_chunk.append({"write_start_ns": ws, "write_completion_ns": wc, "intended_gap_ns": int(gap * 1_000_000_000),
                          "gen_ns": g1 - g0, "write_flush_ns": wc - ws, "broken_pipe": False})
    try:
        proc.stdin.close()
    except BrokenPipeError:
        broken_pipe_count += 1
    total_feeder_ns = time.monotonic_ns() - t_feeder0
    return {"total_bytes": total_bytes, "num_chunks": num_chunks,
            "intended_sleep_ns": intended_sleep_ns, "actual_sleep_ns": actual_sleep_ns,
            "chunk_generation_ns": chunk_generation_ns, "write_flush_elapsed_ns": write_flush_elapsed_ns,
            "total_feeder_ns": total_feeder_ns, "broken_pipe_count": broken_pipe_count,
            "writer_blocking_events": broken_pipe_count,  # DEPRECATED alias; broken-pipe count, NOT backpressure
            "per_chunk": per_chunk}


def run_once(bin_path, mode, cfg, total, chunks, json_path):
    cmd = [bin_path, "--mode", mode,
           "--slot-size", str(cfg["slot_size"]),
           "--slots-per-node", str(cfg["slots_per_node"]),
           "--workers-per-node", str(cfg["workers_per_node"]),
           "--json-out", json_path]
    if mode=="uma_direct":
        cmd += ["--total-slots", str(cfg["total_slots"])]  # ring-capacity parity
    cmd += ["--integrity-mode", str(cfg.get("integrity","full"))]  # full|diagnostic
    if cfg.get("nodes"):
        cmd += ["--nodes", cfg["nodes"]]
    if cfg.get("consumer_delay_ns"):
        cmd += ["--consumer-delay-ns", str(cfg["consumer_delay_ns"])]
    if cfg.get("placement_sampling"):
        cmd += ["--placement-sampling"]
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    feeder = feed_stdin(proc, total, chunks)
    out, err = proc.communicate(timeout=600)
    t1 = time.monotonic()
    result = None
    if os.path.exists(json_path):
        try:
            result = json.load(open(json_path))
        except Exception:
            result = None
    return {"cmd": cmd, "cmd_str": shlex.join(cmd), "returncode": proc.returncode,
            "wall_seconds": t1 - t0, "stderr": err.decode("utf-8", "replace")[-2000:],
            "result": result, "feeder": feeder}


def _canonical_nodes(arg_nodes):
    """Canonicalize node ids EXACTLY like C normalize_nodes (sort+dedupe),
    but REJECT duplicates before launching. Sparse ids allowed. Returns canonical
    comma string or None. C itself also rejects bad/negative ids."""
    if not arg_nodes:
        return None
    parts = [x.strip() for x in arg_nodes.split(",") if x.strip() != ""]
    ids = [int(x) for x in parts]
    if any(i < 0 for i in ids):
        raise ValueError("negative node id not allowed: %r" % arg_nodes)
    if len(set(ids)) != len(ids):
        raise ValueError("duplicate node ids not allowed: %r" % arg_nodes)  # reject (C would dedupe; reject earlier)
    return ",".join(str(i) for i in sorted(ids))


def _discover_node_count():
    try:
        raw = open("/sys/devices/system/node/online").read().strip()
    except OSError:
        return 1
    n = 0
    for part in raw.split(","):
        if "-" in part:
            a, b = part.split("-", 1); n += int(b) - int(a) + 1
        elif part:
            n += 1
    return max(1, n)


_KNOWN_FNV1A64 = {268435456: 18257026184332321573, 1073741824: 6458192279455802149, 4294967296: 9414942110347567909}

def _integrity_ok(res, requested, total_consumed):
    """CORRECTIONS-AUDIT: requested integrity must match C-reported + flags +
       counters + known-answer. Fail closed. Diagnostic != checksum pass."""
    if not isinstance(res, dict):
        return False
    mode = res.get("integrity_mode")
    if mode not in ("full", "diagnostic"):
        return False
    if requested is not None and requested != mode:
        return False
    want = (mode == "full")
    for k in ("byte_integrity_checks", "checksums_enabled", "consumed_stream_checksum_enabled"):
        if k not in res or bool(res.get(k)) != want:
            return False
    for k in ("input_checksum_ops", "consumer_slot_checksum_ops", "consumer_stream_checksum_ops",
              "input_checksum_ns", "consumer_slot_checksum_ns", "consumer_stream_checksum_ns"):
        if k not in res or not isinstance(res.get(k), (int, float)):
            return False
    ops = ("input_checksum_ops", "consumer_slot_checksum_ops", "consumer_stream_checksum_ops")
    times = ("input_checksum_ns", "consumer_slot_checksum_ns", "consumer_stream_checksum_ns")
    if mode == "diagnostic":
        if any(res.get(k, 1) != 0 for k in ops + times):
            return False
    else:  # full + nonempty
        if total_consumed > 0:
            if any(res.get(k, 0) <= 0 for k in ops):
                return False
        if res.get("consumed_stream_fnv1a") != _KNOWN_FNV1A64.get(total_consumed):
            return False
    return True


def _expected_layout(mode):
    return "uma_flat" if mode == "uma_direct" else "numa_sharded"


def _valid_campaign_run(r, total_slots, slot_size, numnodes, slots_per_node):
    """Independent per-run layout + ring-capacity parity + accounting check."""
    res = r.get("result")
    if not isinstance(res, dict):
        return False
    mode = r.get("mode")
    if not _valid_accounting(res):
        return False
    num_slots = res.get("num_slots")
    cap = res.get("total_reserved_capacity")
    if num_slots != total_slots:
        return False
    if cap != num_slots * slot_size:
        return False
    if res.get("layout") != _expected_layout(mode):
        return False
    if mode == "uma_direct":
        if num_slots != total_slots: return False
        if res.get("numa_layout") is not False: return False
        if res.get("numa_policy_calls") != 0 or res.get("numa_affinity_ops") != 0: return False
        if res.get("numa_mbind_calls") != 0 or res.get("numa_madvise_calls") != 0: return False
        if res.get("numa_staging_buffers") != 0 or res.get("numa_prep_workers") != 0: return False
        if res.get("staging_memcpy_ops") != 0: return False
    else:
        if num_slots != numnodes * slots_per_node: return False
    if res.get("total_received", 0) != res.get("total_consumed", -1):
        return False
    # CORRECTIONS-AUDIT: requested integrity must match C-reported + flags + counters + known answer
    if not _integrity_ok(res, r.get("integrity"), res.get("total_consumed", -1)):
        return False
    return True


def _run_valid(r):
    """CORRECTIONS-2: subprocess rc==0 AND C rc==0 AND failed==false AND
    accounting AND valid_campaign_run. invalid evidence still preserved."""
    res = r.get("result")
    if r.get("returncode") != 0:
        return False
    if not isinstance(res, dict) or res.get("rc", 1) != 0:
        return False
    if res.get("failed", True) not in (False, 0):
        return False
    if not _valid_accounting(res):
        return False
    if not r.get("valid_campaign_run"):
        return False
    # CORRECTIONS-2: independently re-verify layout + ring capacity (don't trust flag alone)
    num_slots = res.get("num_slots"); slot_size = res.get("slot_size", 0); cap = res.get("total_reserved_capacity")
    if num_slots is None or cap != num_slots * slot_size:
        return False
    if res.get("layout") != _expected_layout(r.get("mode")):
        return False
    if not _integrity_ok(res, r.get("integrity"), res.get("total_consumed", -1)):
        return False
    return True


def _valid_accounting(res):
    if not isinstance(res, dict):
        return False
    tr = res.get("total_received", 0); tc = res.get("total_copied", 0)
    tp = res.get("total_published", 0); tcons = res.get("total_consumed", 0)
    return (res.get("rc", 1) == 0 and res.get("failed", 1) == 0
            and tr == tc == tp == tcons
            and tr >= 0 and tc >= 0 and tp >= 0 and tcons >= 0)


def summarize_md(campaign, outpath):
    L = ["# Prefault pipeline campaign (fake-NUMA / dev workstation)", "",
         "NOT physical-NUMA evidence; NOT production; no improvement threshold.", ""]
    for cell in campaign["cells"]:
        L.append("## %s schedule=%s reps=%d" % (cell["schedule"], cell["schedule"], cell["reps"]))
        for mode in MODES:
            all_mode = [r for r in cell["runs"] if r["mode"] == mode]
            runs = [r for r in all_mode if _run_valid(r)]   # CORRECTIONS-2: rc+C-rc+failed+accounting+layout+capacity
            if not runs:
                L.append("- %s: no valid runs (0 valid / %d total; invalid evidence preserved)" % (mode, len(all_mode))); continue
            bps = [r["result"].get("effective_ingest_bytes_per_sec", 0) for r in runs]
            ov = [r["result"].get("overlap_summed_worker_ns", 0) for r in runs]
            prep_ratio = [r["result"].get("prepared_ratio", 0) for r in runs]
            med_bps = statistics.median(bps)
            L.append("- **%s**: median_e2e_Bps=%.1f  median_overlap_summed_ns=%d  median_prepared_ratio=%.4f  valid=%d/%d" % (
                mode, med_bps, statistics.median(ov), statistics.median(prep_ratio),
                len(runs), len(all_mode)))
        L.append("")
    with open(outpath, "w") as f:
        f.write("\n".join(L))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default=BIN)
    ap.add_argument("--out", required=True, help="campaign output directory")
    ap.add_argument("--total-bytes", type=int, default=16 * 1024 * 1024)
    ap.add_argument("--slot-size", type=int, default=2 * 1024 * 1024)
    ap.add_argument("--slots-per-node", type=int, default=2)
    ap.add_argument("--workers-per-node", type=int, default=1)
    ap.add_argument("--nodes", default=None, help="comma list of sparse physical node ids (default discovered)")
    ap.add_argument("--schedules", default="continuous,burst-gap,bursty-variable")
    ap.add_argument("--burst-size", type=int, default=256 * 1024)
    ap.add_argument("--continuous-chunk-size", default=None, help="continuous write size; independent of --burst-size; no intentional sleep; comma list => paired chunk-size comparison (e.g. 262144,4194304)")
    ap.add_argument("--gap", type=float, default=0.002)
    ap.add_argument("--consumer-delay-ns", type=int, default=0)
    ap.add_argument("--placement-sampling", action="store_true")
    ap.add_argument("--integrity-mode", default="full", help="full | diagnostic | full,diagnostic | both; randomized mode/integrity ordering")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1234)
    ap.add_argument("--order", default="randomize", choices=["randomize", "alternate", "fixed"])
    ap.add_argument("--modes", default=",".join(MODES))
    ap.add_argument("--min-generations", type=int, default=3,
                    help="ensure total_bytes >= slots*slot_size*min_generations")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    modes = [m for m in args.modes.split(",") if m]
    # CORRECTIONS-AUDIT: optional comma list of continuous chunk sizes (paired comparison); independent of --burst-size
    if args.continuous_chunk_size in (None, ""):
        continuous_sizes = [None]
    elif isinstance(args.continuous_chunk_size, int):
        continuous_sizes = [args.continuous_chunk_size]
    else:
        continuous_sizes = [int(x) for x in str(args.continuous_chunk_size).split(",") if x.strip() != ""]
    _im = args.integrity_mode
    if _im == "both": _im = "full,diagnostic"
    integrities = [x for x in _im.split(",") if x] or ["full"]
    for x in integrities:
        if x not in ("full", "diagnostic"): raise ValueError("bad integrity %r" % x)
    # force many generations: total > ring capacity
    canonical_nodes = _canonical_nodes(args.nodes)      # reject duplicates; canonicalize == C
    if canonical_nodes:
        numnodes = len(canonical_nodes.split(","))
    else:
        numnodes = _discover_node_count()   # match C discovery; don't assume 1
    total_slots = args.slots_per_node * numnodes
    cfg = {"slot_size": args.slot_size, "slots_per_node": args.slots_per_node, "total_slots": total_slots,
           "workers_per_node": args.workers_per_node, "nodes": canonical_nodes,
           "consumer_delay_ns": args.consumer_delay_ns, "placement_sampling": args.placement_sampling, "integrity": args.integrity_mode}
    ring_cap = args.slot_size * total_slots
    total = max(args.total_bytes, ring_cap * args.min_generations)
    rng = random.Random(args.seed)

    campaign = {"schema": "prefault-pipeline-campaign/1", "bin": args.bin,
                "config": cfg, "total_bytes": total, "ring_capacity": ring_cap,
                "min_generations": args.min_generations, "reps": args.reps, "seed": args.seed,
                "order": args.order, "total_slots": total_slots,
                "layout_parity": "NUMA num_nodes*slots_per_node == uma_direct total_slots",
                "environment": {"fake_nua_note": "dev workstation; NOT physical NUMA"},
                "commands": [], "cells": []}

    for schedule in args.schedules.split(","):
        cell = {"schedule": schedule, "reps": args.reps, "runs": []}
        for rep in range(args.reps):
            units = [(m, integ, cs) for m in modes for integ in integrities for cs in continuous_sizes]  # (mode, integrity, chunk-size)
            order = list(units)
            if args.order == "randomize":
                rng.shuffle(order)                                          # randomized balanced mode/integrity/chunk ordering
            elif args.order == "alternate":
                order = order[rep % len(order):] + order[:rep % len(order)]
            sched_rng = random.Random(args.seed + rep)
            for (mode, integ, csize) in order:
                # same deterministic byte stream for all units in this size+rep; only continuous boundaries change
                csize_eff = csize if csize else args.continuous_chunk_size
                chunks = schedule_chunks(total, schedule, args.burst_size, args.gap, random.Random(args.seed + rep), csize_eff)
                tag = "%s.%s" % (mode, integ) if len(integrities) > 1 else mode
                if len(continuous_sizes) > 1: tag = "%s.c%d" % (tag, csize)
                jpath = os.path.join(args.out, "run_%s_%s_%d.json" % (schedule, tag, rep))
                rcfg = dict(cfg); rcfg["integrity"] = integ
                r = run_once(args.bin, mode, rcfg, total, chunks, jpath)
                r["mode"] = mode; r["integrity"] = integ; r["rep"] = rep; r["schedule"] = schedule; r["continuous_chunk_size"] = csize_eff
                r["total_slots"] = total_slots; r["layout"] = (r["result"] or {}).get("layout"); r["numa_layout"] = (r["result"] or {}).get("numa_layout")
                r["valid_campaign_run"] = _valid_campaign_run(r, total_slots, args.slot_size, numnodes, args.slots_per_node)
                cell["runs"].append(r); campaign["commands"].append(r["cmd_str"])
                # raw artifacts
                logp = os.path.join(args.out, "run_%s_%s_%d.stderr.log" % (schedule, tag, rep))
                open(logp, "w").write(r["stderr"])
                fp = os.path.join(args.out, "run_%s_%s_%d.feeder.json" % (schedule, tag, rep))   # producer timing record
                open(fp, "w").write(json.dumps(r.get("feeder", {}), indent=1, sort_keys=True))
        campaign["cells"].append(cell)

    n_sched = len(args.schedules.split(","))
    campaign["campaign_size"] = n_sched * args.reps * len(modes) * len(integrities) * len(continuous_sizes)
    campaign["numnodes"] = numnodes; campaign["total_slots"] = total_slots; campaign["slot_size"] = args.slot_size
    campaign["campaign_sizes"] = {"n_schedules": n_sched, "reps": args.reps, "modes": len(modes), "integrities": len(integrities), "continuous_sizes": len(continuous_sizes), "total": campaign["campaign_size"]}
    actual_runs = [r for c in campaign["cells"] for r in c["runs"]]
    campaign["expected_runs"] = campaign["campaign_size"]; campaign["actual_runs"] = len(actual_runs)
    # CORRECTIONS-2: subprocess rc + C rc + failed + valid_campaign_run + expected==actual count; invalid evidence preserved
    campaign["all_runs_valid"] = (len(actual_runs) == campaign["campaign_size"]) and all(_run_valid(r) for r in actual_runs)
    with open(os.path.join(args.out, "campaign.json"), "w") as f:
        json.dump(campaign, f, indent=1, sort_keys=True)
    summarize_md(campaign, os.path.join(args.out, "summary.md"))
    print("wrote", os.path.join(args.out, "campaign.json"))
    return 0 if campaign["all_runs_valid"] else 1   # nonzero if any invalid; artifacts preserved

if __name__ == "__main__":
    sys.exit(main())
