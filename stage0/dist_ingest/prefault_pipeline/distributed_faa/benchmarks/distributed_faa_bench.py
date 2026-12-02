#!/usr/bin/env python3
"""
WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1 benchmark /
campaign orchestrator.

Isolated Stage0 experiment. NOT production. Does NOT modify the existing
prefault_pipeline baseline or prefault_bench.py; baseline cells are run
through the EXISTING `prefault_pipeline` binary + EXISTING `prefault_bench.py`
driver UNCHANGED, reading its raw `campaign.json`; metrics are not
reinterpreted. New distributed-FAA cells run `distributed_faa`.

Comparison matrix:
  baseline (4): uma_direct, lazy, serial_madvise, pipeline_madvise
  distributed (6): {pwrite,mmap} x {lazy,serial_madvise,pipeline_madvise}
  claim sizes Q: 256KiB,512KiB,1MiB,2MiB,4MiB
  baseline: slot_size=Q, slots_per_node=4MiB/Q (+ uma_direct total-slots parity)
  ring capacity per node = 4 MiB (both baseline + distributed)

Actual sequential stdin/pipe input. Identical deterministic input pattern +
producer schedule + producer write size for every compared mode in a cell.
--claim-size is independent of --continuous-chunk-size.

Profiles: local-smoke | rental-core | rental-extended.
--dry-run / --manifest-only prints the full expected matrix + total count.
Nothing in rental-core / rental-extended is executed by local-smoke.
Mixed campaign with any invalid run returns nonzero and preserves raw evidence.
External process-group watchdog is the operator's responsibility (see
RENTAL_MATRIX.md); this driver does NOT rely on communicate(timeout=...) alone.
"""
import argparse, json, os, random, shlex, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.dirname(HERE)                       # distributed_faa/
BASELINE_PKG = os.path.dirname(PKG)               # prefault_pipeline/
DFA_BIN = os.path.join(PKG, "distributed_faa")
BASE_BIN = os.path.join(BASELINE_PKG, "prefault_pipeline")
BASE_DRIVER = os.path.join(BASELINE_PKG, "benchmarks", "prefault_bench.py")

CLAIM_SIZES = {"256K": 262144, "512K": 524288, "1M": 1048576, "2M": 2097152, "4M": 4194304}
CLAIM_NAMES = ["256K", "512K", "1M", "2M", "4M"]
RING_CAP_PER_NODE = 4 * 1024 * 1024
BASELINE_MODES = ["uma_direct", "lazy", "serial_madvise", "pipeline_madvise"]
DEST = ["pwrite", "mmap"]
PREP = ["lazy", "serial_madvise", "pipeline_madvise"]
NEW_MODES = [d + "_" + p for d in DEST for p in PREP]
ALL_FAMILIES = BASELINE_MODES + NEW_MODES
SCHEDULES = ["continuous", "burst-gap", "bursty-variable"]
_PATTERN = bytes(range(256))

def claim_bytes(name): return CLAIM_SIZES[name]
def slots_per_node(q): spn = RING_CAP_PER_NODE // q; assert spn >= 1 and RING_CAP_PER_NODE % q == 0; return spn
def ring_capacity(q, numnodes, mode):
    spn = slots_per_node(q); total = spn * (numnodes if mode != "uma_direct" else 1) * (1 if mode=="uma_direct" else 1)
    if mode == "uma_direct": total_slots = spn * numnodes; return total_slots * q
    return spn * numnodes * q

def _det_chunk(off, n):
    if n <= 0: return b""
    shift = off & 255; reps = (shift + n + 255) // 256; blob = _PATTERN * reps
    return blob[shift:shift + n]

def schedule_chunks(total, schedule, burst_size, gap_s, rng, continuous_chunk_size=None):
    chunks = []
    if schedule == "continuous":
        csize = continuous_chunk_size or (burst_size or total); off = 0
        while off < total: b = min(csize, total - off); chunks.append((b, 0.0)); off += b
    elif schedule == "burst-gap":
        off = 0
        while off < total: b = min(burst_size, total - off); chunks.append((b, gap_s)); off += b
    elif schedule == "bursty-variable":
        off = 0
        while off < total:
            b = min(max(1, int(rng.uniform(1, max(1, burst_size)))), total - off); g = rng.uniform(0.0, gap_s); chunks.append((b, g)); off += b
    else: raise ValueError("unknown schedule %r" % schedule)
    return chunks

def feed_stdin(proc, total, chunks, continuous_chunk_size=None, schedule=None, burst_size=None, gap=None, rng_seed=None):
    broken = 0; off = 0; num = 0; tb = 0; intended = int(sum(max(0.0, g) for (_b, g) in chunks) * 1e9)
    actual_sleep = 0; gen_ns = 0; write_ns = 0; per_chunk = []; t0 = time.monotonic_ns()
    for (b, gsleep) in chunks:
        if gsleep > 0: s0 = time.monotonic_ns(); time.sleep(gsleep); s1 = time.monotonic_ns(); actual_sleep += (s1 - s0)
        g0 = time.monotonic_ns(); chunk = _det_chunk(off, b); g1 = time.monotonic_ns(); gen_ns += (g1 - g0)
        off += b; tb += b; num += 1; ws = time.monotonic_ns()
        try:
            proc.stdin.write(chunk); proc.stdin.flush(); wc = time.monotonic_ns(); write_ns += (wc - ws)
        except BrokenPipeError:
            wc = time.monotonic_ns(); write_ns += (wc - ws); broken += 1
            per_chunk.append({"write_start_ns": ws, "write_completion_ns": wc, "intended_gap_ns": int(gsleep * 1e9), "gen_ns": g1 - g0, "write_flush_ns": wc - ws, "broken_pipe": True, "write_len": b}); break
        per_chunk.append({"write_start_ns": ws, "write_completion_ns": wc, "intended_gap_ns": int(gsleep * 1e9), "gen_ns": g1 - g0, "write_flush_ns": wc - ws, "broken_pipe": False, "write_len": b})
    try: proc.stdin.close()
    except BrokenPipeError: broken += 1
    total_ns = time.monotonic_ns() - t0
    return {"total_bytes": tb, "num_chunks": num, "intended_sleep_ns": intended, "actual_sleep_ns": actual_sleep,
            "chunk_generation_ns": gen_ns, "write_flush_elapsed_ns": write_ns, "total_feeder_ns": total_ns,
            "broken_pipe_count": broken, "continuous_chunk_size": continuous_chunk_size, "schedule": schedule,
            "burst_size": burst_size, "gap": gap, "rng_seed": rng_seed, "per_chunk": per_chunk}

_FNV_CACHE = {}
def fnv1a64_known_pattern(total):
    """Independent known-answer for byte==off&0xff stream; cached per total."""
    if total in _FNV_CACHE: return _FNV_CACHE[total]
    h = 14695981039346656037; off = 0
    while off < total:
        n = min(1 << 20, total - off); shift = off & 255
        blob = (_PATTERN * ((shift + n + 255) // 256))[shift:shift + n]
        for b in blob: h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
        off += n
    _FNV_CACHE[total] = h; return h

def canonical_nodes(arg_nodes, discovered=None):
    if arg_nodes:
        parts = [x.strip() for x in arg_nodes.split(",") if x.strip() != ""]
        ids = [int(x) for x in parts]
        if any(i < 0 for i in ids): raise ValueError("negative node id")
        if len(set(ids)) != len(ids): raise ValueError("duplicate node ids")
        return ",".join(str(i) for i in sorted(ids))
    if discovered: return discovered
    return None

def discover_nodes():
    try:
        raw = open("/sys/devices/system/node/online").read().strip(); ids = []
        for part in raw.split(","):
            if "-" in part: a, b = part.split("-", 1); ids.extend(range(int(a), int(b) + 1))
            elif part: ids.append(int(part))
        return ",".join(str(i) for i in sorted(set(ids))) or "0"
    except OSError: return "0"

def numnodes_of(nodes): return len([x for x in nodes.split(",") if x != ""])

# ---------------- new distributed run ----------------
def run_new_once(bin_path, mode, cfg, total, chunks, json_path, timeout):
    dest, prep = mode.split("_", 1); prep = prep if prep != "serial_madvise" else "serial_madvise"
    # mode names: pwrite_lazy etc; dest + '_' + prep where prep contains '_'
    for p in PREP:
        if mode.endswith("_" + p): dest = mode[:-(len(p) + 1)]; prep = p; break
    cmd = [bin_path, "--mode", dest, "--prep", prep, "--claim-size", cfg["claim_name"],
           "--nodes", cfg["nodes"], "--integrity-mode", cfg["integrity"], "--json-out", json_path]
    if cfg.get("nohugepage"): cmd.append("--nohugepage")
    if cfg.get("placement_sampling"): cmd.append("--placement-sampling")
    if cfg.get("mempolicy"): cmd += ["--mempolicy", cfg["mempolicy"]]
    t0 = time.monotonic(); proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    feeder = feed_stdin(proc, total, chunks, cfg.get("continuous_chunk_size"), schedule=cfg.get("schedule"), burst_size=cfg.get("burst_size"), gap=cfg.get("gap"), rng_seed=cfg.get("rng_seed")); out, err = proc.communicate(timeout=timeout); t1 = time.monotonic()
    result = None
    if os.path.exists(json_path):
        try: result = json.load(open(json_path))
        except Exception: result = None
    return {"cmd": cmd, "cmd_str": shlex.join(cmd), "returncode": proc.returncode, "wall_seconds": t1 - t0,
            "stderr": err.decode("utf-8", "replace")[-2000:], "result": result, "feeder": feeder}

# ---------------- baseline run via EXISTING prefault_bench.py UNCHANGED ----------------
def run_baseline_cell(driver, base_bin, mode, q, cfg, total, schedule, outdir, reps, timeout):
    spn = slots_per_node(q); tmp = tempfile.mkdtemp(prefix="dfa_base_")
    cmd = [sys.executable, driver, "--bin", base_bin, "--out", tmp, "--total-bytes", str(total),
           "--slot-size", str(q), "--slots-per-node", str(spn), "--workers-per-node", "1",
           "--nodes", cfg["nodes"], "--schedules", schedule, "--burst-size", str(cfg["burst_size"]),
           "--continuous-chunk-size", str(cfg["continuous_chunk_size"]), "--gap", str(cfg["gap"]),
           "--reps", str(reps), "--order", "randomize", "--seed", str(cfg["seed"]),
           "--modes", mode, "--integrity-mode", cfg["integrity"], "--min-generations", "0"]
    rc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout).returncode
    camp = None; cpath = os.path.join(tmp, "campaign.json")
    if os.path.exists(cpath):
        try: camp = json.load(open(cpath))
        except Exception: camp = None
    # preserve raw artifacts
    raw_out = os.path.join(outdir, "baseline_raw_%s" % os.path.basename(tmp))   # unique per invocation; no overwrite across repetitions
    os.makedirs(raw_out, exist_ok=True)
    if os.path.isdir(tmp):
        for fn in os.listdir(tmp):
            try:
                src = os.path.join(tmp, fn); dst = os.path.join(raw_out, fn)
                if os.path.isfile(src): open(dst, "wb").write(open(src, "rb").read())
            except OSError: pass
    runs = []
    if camp:
        for cell in camp.get("cells", []):
            for r in cell.get("runs", []): runs.append(r)
    return {"returncode": rc, "campaign": camp, "runs": runs, "raw_dir": raw_out, "cmd_str": shlex.join(cmd)}

def _qname(q):
    for k, v in CLAIM_SIZES.items():
        if v == q: return k
    return str(q)

# ---------------- validity ----------------

def _schedule_expected_chunks(total, schedule, burst_size, gap_s, rng, csize):
    return schedule_chunks(total, schedule, burst_size, gap_s, rng, csize)

_WRITE_LEN_KEYS = ("write_len", "write_length", "len", "bytes", "n", "chunk_bytes", "write_bytes")
def _chunk_write_len_info(c):
    """distinguish field ABSENT vs present-but-malformed vs valid positive int; bool rejected."""
    if not isinstance(c, dict): return (False, False, None)
    for k in _WRITE_LEN_KEYS:
        if k in c:
            v = c[k]
            if isinstance(v, bool) or not isinstance(v, int) or v <= 0: return (True, False, None)   # present but malformed
            return (True, True, v)
    return (False, False, None)   # genuinely absent
def _chunk_write_len(c):
    present, valid, val = _chunk_write_len_info(c); return val if (present and valid) else None
def _chunk_gap_ns(c):
    if isinstance(c, dict) and "intended_gap_ns" in c:
        v = c["intended_gap_ns"]
        if isinstance(v, bool) or not isinstance(v, (int, float)) or v < 0: return None
        return int(v)
    return None

def _ceil_div(a, b): return (a + b - 1) // b if b > 0 else None

def actual_write_validation(feeder, schedule, total, csize, burst_size=262144, gap=0.0, rng_seed=0, baseline_unobserved_writes=False):
    """Validate ACTUAL producer writes, not just requested/configured size.
    Returns (ok, detail). Continuous: num_chunks==ceil(S/C); every non-final
    write==C; final==S%C or C; sum==S; total_bytes==S; broken==0; per_chunk
    count==num_chunks. Non-continuous: validate against schedule's actual
    expected write sequence. Requires per-write evidence OR an unambiguous
    structure; incomplete evidence -> not ok."""
    if not isinstance(feeder, dict): return (False, "no feeder record")
    if schedule is None or schedule == "": return (False, "missing schedule metadata")   # no default continuous
    if feeder.get("broken_pipe_count") != 0 or "broken_pipe_count" not in feeder: return (False, "broken_pipe or missing broken_pipe_count")
    if feeder.get("total_bytes") != total: return (False, "total_bytes != requested total")
    num_chunks = feeder.get("num_chunks")
    per_chunk = feeder.get("per_chunk", [])
    if num_chunks is None: return (False, "missing num_chunks")
    if len(per_chunk) != num_chunks: return (False, "len(per_chunk)!=num_chunks")
    # per-chunk broken flags
    for c in per_chunk:
        if isinstance(c, dict) and c.get("broken_pipe"): return (False, "per-chunk broken_pipe")
    # PARTIAL + MALFORMED per-write evidence fails closed; only genuinely-absent eligible for fallback
    infos = [_chunk_write_len_info(c) for c in per_chunk]
    present = [p for (p, _v, _x) in infos]; valid = [v for (_p, v, _x) in infos]
    if any(present) and not all(valid): return (False, "partial or malformed per-write evidence")   # present-but-malformed rejected, not treated as absent
    # expected write sequence from schedule (authoritative structure) FIRST
    try:
        import random as _r
        exp = schedule_chunks(total, schedule, burst_size, gap, _r.Random(rng_seed), csize)
    except Exception:
        exp = None
    exp_lens = [b for (b, _g) in exp] if exp is not None else None
    # per-write intended-gap sequence must match expected (not just lengths)
    exp_gaps_ns = [int(g * 1e9) for (_b, g) in exp] if exp is not None else None   # match feeder int(gap*1e9); no rounding
    actual_gaps_ns = [_chunk_gap_ns(c) for c in per_chunk]
    # COMPLETE per-write gap evidence required; no all-absent fallback; reject partial + malformed
    if len(actual_gaps_ns) != num_chunks or not all(g is not None for g in actual_gaps_ns):
        return (False, "missing or malformed per-write intended_gap_ns")
    if exp_gaps_ns is not None and actual_gaps_ns != exp_gaps_ns: return (False, "intended gap sequence != expected schedule")
    if exp_lens is not None:
        if len(exp_lens) != num_chunks: return (False, "num_chunks != expected schedule length %d" % len(exp_lens))
    # actual per-write lengths
    actual = [x for (_p, _v, x) in infos]
    if all(a is not None for a in actual):
        if sum(actual) != total: return (False, "sum(actual writes) != total")
        if exp_lens is not None and actual != exp_lens: return (False, "actual write lengths != expected schedule")
        if schedule == "continuous" and csize:
            n = len(actual)
            for i, a in enumerate(actual):
                want = csize if i < n - 1 else (total - csize * (n - 1))
                if a != want: return (False, "write %d len %d != %d" % (i, a, want))
            if num_chunks != _ceil_div(total, csize): return (False, "num_chunks != ceil(S/C)")
    else:
        # NO per-write lengths. allow only explicitly supported STRUCTURAL fallback.
        if not baseline_unobserved_writes:
            return (False, "no per-write evidence and no structural fallback permitted")
        # protected baseline does not record individual write lengths; derive ONLY when unambiguous:
        # deterministic schedule_chunks + num_chunks + total_bytes + no-broken + per-chunk count + schedule params.
        if exp_lens is not None:
            if num_chunks != len(exp_lens): return (False, "num_chunks != expected schedule length")
            if sum(exp_lens) != total: return (False, "reconstructed writes != total")
        else:
            if schedule == "continuous":
                if not csize: return (False, "missing continuous chunk size")
                if num_chunks != _ceil_div(total, csize): return (False, "num_chunks != ceil(S/C)")
        if len(per_chunk) != num_chunks: return (False, "per_chunk count != num_chunks")
    return (True, "actual writes validated")

def new_run_valid(r, requested_total=None, requested_chunk_size=None, schedule=None, burst_size=None, gap=None, rng_seed=None):
    res = r.get("result")
    if not isinstance(res, dict): return False
    if r.get("returncode") != 0 or res.get("rc", 1) != 0 or res.get("failed", True) not in (False, 0): return False
    tr = res.get("total_received", 0); tm = res.get("total_materialized", res.get("total_copied", 0)); tp = res.get("total_published", 0); tc = res.get("total_consumed", 0)
    if not (tr == tm == tp == tc and tr >= 0): return False
    # exact requested-versus-consumed byte equality (no early EOF / short input / truncation)
    if requested_total is not None and not (tr == requested_total == tc == tm == tp): return False
    # reject any producer broken pipe; verify producer actually delivered all requested bytes
    feeder = r.get("feeder") or {}
    if not isinstance(feeder, dict): return False
    if "broken_pipe_count" not in feeder or feeder["broken_pipe_count"] != 0: return False   # no inference from missing counters
    if requested_total is not None and feeder.get("total_bytes") != requested_total: return False   # no substitution for absent producer measurements
    # require reported feeder chunk size == requested cell value; reject missing/mismatched
    if requested_chunk_size is not None:
        if "continuous_chunk_size" not in feeder or feeder["continuous_chunk_size"] != requested_chunk_size: return False
    # VALIDATE ACTUAL PRODUCER WRITES against schedule generated with EXACT params
    _sched = schedule   # passed explicitly; no fallback; no default continuous
    if _sched is None or _sched == "": return False   # missing schedule invalidates
    _tot = requested_total if requested_total is not None else tr
    _burst = burst_size if burst_size is not None else feeder.get("burst_size")
    _gap = gap if gap is not None else feeder.get("gap")
    _seed = rng_seed if rng_seed is not None else feeder.get("rng_seed")
    _csize = requested_chunk_size if requested_chunk_size is not None else feeder.get("continuous_chunk_size")
    # require schedule metadata present + matching
    if _sched != (feeder.get("schedule") or r.get("schedule")): return False
    if _gap is not None and feeder.get("gap") is not None and _gap != feeder.get("gap"): return False   # recorded gap == explicit
    if _sched != "continuous":
        if feeder.get("burst_size") is None or feeder.get("gap") is None or feeder.get("rng_seed") is None: return False
        if _burst is None or _gap is None or _seed is None: return False
    _burst_eff = _burst if _burst is not None else 262144; _gap_eff = _gap if _gap is not None else 0.0; _seed_eff = _seed if _seed is not None else 0
    # explicitly compare recorded burst_size + rng_seed + gap against parameters passed in
    if feeder.get("burst_size") is not None and _burst is not None and feeder["burst_size"] != _burst: return False
    if feeder.get("rng_seed") is not None and _seed is not None and feeder["rng_seed"] != _seed: return False
    if feeder.get("gap") is not None and _gap is not None and feeder["gap"] != _gap: return False
    _aw_ok, _ = actual_write_validation(feeder, _sched, _tot, _csize, burst_size=_burst_eff, gap=_gap_eff, rng_seed=_seed_eff)
    if not _aw_ok: return False
    if res.get("numa_mbind_calls", 0) != 0: return False
    if res.get("numa_set_mempolicy_calls", 0) < 1: return False
    if res.get("slots_quarantined", 0) != 0: return False
    if res.get("slots_free", 0) != res.get("num_slots", -1): return False
    if res.get("invalid_slots", 0) != 0: return False
    if res.get("missing_claims", 0) or res.get("overlap_claims", 0) or res.get("duplicate_claims", 0) or res.get("out_of_range_claims", 0): return False
    # policy-call invariant per claimer + prep helper
    for n in res.get("per_node", []):
        cl = n.get("claimer", {}); 
        if cl.get("set_mempolicy_calls") != 1: return False
        if cl.get("startup_ok") != 1: return False
        ph = n.get("prep_helper")
        if ph is not None and ph.get("set_mempolicy_calls") != 1: return False
    if res.get("integrity_mode") == "full":
        if not res.get("byte_integrity_checks") or not res.get("checksums_enabled") or not res.get("consumed_stream_checksum_enabled"): return False
        # independent known-answer for requested length (not just internal consistency)
        kn_total = requested_total if requested_total is not None else tc
        if kn_total > 0 and res.get("consumed_stream_fnv1a") != fnv1a64_known_pattern(kn_total): return False
    # nohugepage requested must have taken effect
    if res.get("nohugepage") and not res.get("nohugepage_applied"): return False
    # claim-integrity audit counters (computed, not hardcoded)
    for k in ("missing_claims", "overlap_claims", "duplicate_claims", "out_of_range_claims"): 
        if res.get(k, 0) != 0: return False
    return True

def baseline_run_valid(r, total_consumed=None, requested_total=None, requested_chunk_size=None, burst_size=262144, gap=0.0, rng_seed=0):
    res = r.get("result")
    if not isinstance(res, dict): return False
    if r.get("returncode") != 0 or res.get("rc", 1) != 0 or res.get("failed", True) not in (False, 0): return False
    tr = res.get("total_received", 0); tc = res.get("total_consumed", -1); tcop = res.get("total_copied", 0); tp = res.get("total_published", 0)
    if not (tr == tc == tcop == tp): return False
    total_consumed = tr
    # exact requested-versus-consumed byte equality
    if requested_total is not None and not (tr == requested_total == tc): return False
    if res.get("slots_quarantined", 0) != 0: return False
    # reject any producer broken pipe
    feeder = r.get("feeder") or {}
    if not isinstance(feeder, dict): return False
    if "broken_pipe_count" not in feeder or feeder["broken_pipe_count"] != 0: return False   # no inference from missing counters
    if requested_total is not None and feeder.get("total_bytes") != requested_total: return False   # no substitution
    # require reported feeder chunk size == requested cell value; reject missing/mismatched
    if requested_chunk_size is not None:
        reported = r.get("continuous_chunk_size")
        if reported is None: reported = feeder.get("continuous_chunk_size")   # accept either location; require present
        if reported != requested_chunk_size: return False
    # VALIDATE ACTUAL PRODUCER WRITES, not just requested/configured size
    sched = r.get("schedule")   # no default continuous; missing schedule invalidates
    if sched is None: return False
    _aw_ok, _aw_detail = actual_write_validation(feeder, sched, requested_total if requested_total is not None else total_consumed,
                                                 requested_chunk_size, burst_size=burst_size, gap=gap, rng_seed=rng_seed,
                                                 baseline_unobserved_writes=True)
    if not _aw_ok: return False
    # independent known-answer checksum (do not rely solely on baseline's own table); requested length
    kn_total = requested_total if requested_total is not None else total_consumed
    if res.get("integrity_mode") == "full" and kn_total > 0:
        if res.get("consumed_stream_fnv1a") != fnv1a64_known_pattern(kn_total): return False
    return True

# ---------------- matrix construction ----------------
def build_matrix(profile, claim_names, input_sizes, reps, nodes, schedule_list, feeder_sizes, integrity, nohugepage, placement):
    """Return list of cells. Each cell = one (family,Q,input_size,schedule,feeder,thp,rep-block) unit."""
    nn = numnodes_of(nodes); cells = []
    def add(family, qname, isize, sched, feeder, integ, thp, tag, reps_n):
        q = CLAIM_SIZES[qname]; kind = "baseline" if family in BASELINE_MODES else "distributed"
        spn = slots_per_node(q); total_slots = spn * nn * (numnodes_of(nodes) if False else 1)
        cells.append({"family": family, "kind": kind, "claim_name": qname, "claim_size": q, "input_size": isize,
                      "schedule": sched, "continuous_chunk_size": feeder, "integrity": integ, "nohugepage": thp,
                      "placement_sampling": placement, "reps": reps_n, "tag": tag,
                      "slots_per_node": spn, "ring_capacity": spn * nn * q, "nodes": nodes, "num_nodes": nn})
    if profile == "local-smoke":
        isz = input_sizes[0] if input_sizes else 262144
        scheds = schedule_list if schedule_list else ["continuous"]
        for sched in scheds:
            for family in BASELINE_MODES + NEW_MODES:
                for qname in claim_names:
                    add(family, qname, isz, sched, feeder_sizes[0], integrity, nohugepage, "local", reps)
        return cells
    if profile in ("rental-core", "rental-extended"):
        feeder0 = feeder_sizes[0]
        # 14.1 primary continuous diagnostic matrix: 10*5*2*5=500
        for family in BASELINE_MODES + NEW_MODES:
            for qname in claim_names:
                for isz in [1024**3, 4 * 1024**3]:
                    add(family, qname, isz, "continuous", feeder0, "diagnostic", nohugepage, "primary", 5)
        # 14.2 full-integrity correctness: 10*5*1=50 @256MiB
        for family in BASELINE_MODES + NEW_MODES:
            for qname in claim_names:
                add(family, qname, 256 * 1024**2, "continuous", feeder0, "full", nohugepage, "fullintegrity", 1)
        # 14.3 feeder granularity sensitivity: 10*2*2*2*3=120 @4MiB feeder
        for family in BASELINE_MODES + NEW_MODES:
            for qname in ["256K", "2M"]:
                for isz in [1024**3, 4 * 1024**3]:
                    add(family, qname, isz, "continuous", 4 * 1024 * 1024, "diagnostic", nohugepage, "feeder4M", 3)
        if profile == "rental-extended":
            # 14.4 schedule sensitivity (extended; NOT part of rental-core count)
            for sched in ["burst-gap", "bursty-variable"]:
                for family in BASELINE_MODES + NEW_MODES:
                    for qname in ["256K", "2M", "4M"]:
                        add(family, qname, 1024**3, sched, feeder0, "diagnostic", nohugepage, "sched-" + sched, 3)
            for sched in ["continuous"]:
                for family in BASELINE_MODES + NEW_MODES:
                    for qname in ["256K", "2M", "4M"]:
                        add(family, qname, 1024**3, sched, feeder0, "diagnostic", nohugepage, "sched-" + sched, 1)
            # 14.5 THP + placement sensitivity (not primary throughput evidence; overhead separate)
            for family in NEW_MODES:
                for qname in ["256K", "2M"]:
                    for dest in ["pwrite", "mmap"]:
                        if not family.startswith(dest): continue
                        add(family, qname, 256 * 1024**2, "continuous", feeder0, "full", False, "thp-default", 1)
                        add(family, qname, 256 * 1024**2, "continuous", feeder0, "full", True, "thp-nohugepage", 1)
        return cells
    raise ValueError("unknown profile %r" % profile)

def counts_for(cells):
    total = sum(c["reps"] for c in cells)
    by_kind = {}
    for c in cells: by_kind[c["kind"]] = by_kind.get(c["kind"], 0) + c["reps"]
    return {"cells": len(cells), "total_runs": total, "by_kind": by_kind}

# ---------------- main ----------------
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=DFA_BIN); ap.add_argument("--baseline-bin", default=BASE_BIN); ap.add_argument("--baseline-driver", default=BASE_DRIVER)
    ap.add_argument("--out", required=True)
    ap.add_argument("--profile", default="local-smoke", choices=["local-smoke", "rental-core", "rental-extended"])
    ap.add_argument("--dry-run", action="store_true"); ap.add_argument("--manifest-only", action="store_true"); ap.add_argument("--execute", action="store_true", help="actually run rental-core/rental-extended (opt-in; rental NOT launched by default; NOT a physical rental in this work order)")
    ap.add_argument("--claim-size", default="256K,512K,1M,2M,4M", help="comma list of 256K,512K,1M,2M,4M")
    ap.add_argument("--input-size", type=int, default=None); ap.add_argument("--total-bytes", type=int, default=None)
    ap.add_argument("--nodes", default=None); ap.add_argument("--reps", type=int, default=None)
    ap.add_argument("--seed", type=int, default=1234); ap.add_argument("--continuous-chunk-size", default="262144", help="producer write size(s), comma list; independent of --claim-size; NOT --burst-size")
    ap.add_argument("--schedule", default="continuous"); ap.add_argument("--burst-size", type=int, default=262144); ap.add_argument("--gap", type=float, default=0.002)
    ap.add_argument("--integrity-mode", default=None, choices=["full", "diagnostic"]); ap.add_argument("--placement-sampling", action="store_true"); ap.add_argument("--nohugepage", action="store_true")
    ap.add_argument("--mempolicy", default=None, choices=["bind", "preferred"]); ap.add_argument("--timeout", type=int, default=600)
    args = ap.parse_args()

    claim_names = [c for c in args.claim_size.split(",") if c]; 
    for c in claim_names:
        if c not in CLAIM_SIZES: ap.error("bad claim size %r; supported %s" % (c, ",".join(CLAIM_NAMES)))
    feeder_sizes = [int(x) for x in args.continuous_chunk_size.split(",") if x.strip()]; 
    if not feeder_sizes: feeder_sizes = [262144]
    nodes = canonical_nodes(args.nodes, discover_nodes()); nn = numnodes_of(nodes)
    os.makedirs(args.out, exist_ok=True)

    if args.profile == "local-smoke":
        input_sizes = [args.input_size or args.total_bytes or 262144]; reps = args.reps if args.reps is not None else 1
        integrity = args.integrity_mode or "full"
    else:
        input_sizes = [args.input_size or args.total_bytes or (1024**3)]; reps = args.reps if args.reps is not None else 5; integrity = args.integrity_mode or "diagnostic"
    sched_list = args.schedule.split(",") if args.schedule else ["continuous"]

    cells = build_matrix(args.profile, claim_names, input_sizes, reps, nodes, sched_list, feeder_sizes, integrity, args.nohugepage, args.placement_sampling)
    # local-smoke uses reps=1 already inside; rental-* have own reps
    cnt = counts_for(cells)
    manifest = {"schema": "distributed-faa-campaign/1", "profile": args.profile, "nodes": nodes, "num_nodes": nn,
                "claim_sizes": claim_names, "ring_capacity_per_node": RING_CAP_PER_NODE, "slots_per_node_table": {k: slots_per_node(v) for k, v in CLAIM_SIZES.items()},
                "families": BASELINE_MODES + NEW_MODES, "baseline_modes": BASELINE_MODES, "distributed_modes": NEW_MODES,
                "seed": args.seed, "feeder_sizes": feeder_sizes, "integrity_mode": integrity, "schedule": args.schedule,
                "expected_counts": cnt, "cells": cells}
    # reproducible balanced randomized order per rep
    order_rng = random.Random(args.seed)
    with open(os.path.join(args.out, "manifest.json"), "w") as f: json.dump(manifest, f, indent=1, sort_keys=True)

    if args.dry_run or args.manifest_only or args.profile in ("rental-core", "rental-extended") and (args.dry_run or args.manifest_only):
        print(json.dumps({"profile": args.profile, "nodes": nodes, "expected_counts": cnt}, indent=1))
        print("total_runs=%d cells=%d" % (cnt["total_runs"], cnt["cells"]))
        print("manifest written to", os.path.join(args.out, "manifest.json"))
        return 0

    # ---------------- execution ----------------
    # local-smoke always executes; rental profiles are NOT launched by default (opt-in --execute);
    # --dry-run/--manifest-only prints full matrix + count without executing; this work order does NOT run a physical rental.
    if args.profile != "local-smoke" and not args.execute:
        print("profile %s is rental; prepared manifest only (opt-in --execute to run; NOT a physical rental in this work order)" % args.profile)
        print(json.dumps({"expected_counts": cnt}, indent=1)); return 0

    rng = order_rng; results = []; expected = cnt["total_runs"]; valid = 0
    work = []
    for cell in cells:
        for rep in range(cell["reps"]): work.append((cell, rep))
    rng.shuffle(work)   # randomized balanced execution order
    tmp = tempfile.mkdtemp(prefix="dfa_runs_")
    for idx, (cell, rep) in enumerate(work):
        total = cell["input_size"]; q = cell["claim_size"]; fam = cell["family"]
        chunks = schedule_chunks(total, cell["schedule"], args.burst_size, args.gap, random.Random(args.seed + rep), cell["continuous_chunk_size"])
        cfg = {"claim_name": cell["claim_name"], "nodes": cell["nodes"], "integrity": cell["integrity"],
               "nohugepage": cell["nohugepage"], "placement_sampling": cell["placement_sampling"], "mempolicy": args.mempolicy,
               "continuous_chunk_size": cell["continuous_chunk_size"], "burst_size": args.burst_size, "gap": args.gap, "seed": args.seed,
               "schedule": cell["schedule"], "rng_seed": args.seed + rep}
        raw = None; ok = False; kind = cell["kind"]
        try:
            if kind == "distributed":
                jp = os.path.join(tmp, "run_%d.json" % idx); r = run_new_once(args.bin, fam, cfg, total, chunks, jp, args.timeout)
                ok = new_run_valid(r, requested_total=total, requested_chunk_size=cell["continuous_chunk_size"], schedule=cell["schedule"], burst_size=args.burst_size, gap=args.gap, rng_seed=args.seed + rep); raw = r
            else:
                # baseline through EXISTING prefault_bench.py UNCHANGED, one cell, reps=1
                bcfg = {"nodes": cell["nodes"], "integrity": cell["integrity"], "continuous_chunk_size": cell["continuous_chunk_size"], "burst_size": args.burst_size, "gap": args.gap, "seed": args.seed + rep}   # match distributed rng_seed = args.seed + outer rep
                b = run_baseline_cell(args.baseline_driver, args.baseline_bin, fam, q, bcfg, total, cell["schedule"], args.out, 1, args.timeout)
                runs = b["runs"]; ok = bool(runs) and all(baseline_run_valid(r, requested_total=total, requested_chunk_size=bcfg["continuous_chunk_size"], burst_size=bcfg["burst_size"], gap=bcfg["gap"], rng_seed=bcfg["seed"] + r.get("rep", 0)) for r in runs) and b["returncode"] in (0,1)
                raw = {"returncode": b["returncode"], "results": [r.get("result") for r in runs], "raw_dir": b["raw_dir"], "cmd_str": b["cmd_str"], "feeder": [r.get("feeder") for r in runs]}
        except subprocess.TimeoutExpired:
            ok = False; raw = {"timeout": True}
        except Exception as ex:
            ok = False; raw = {"exception": repr(ex)}
        if ok: valid += 1
        rec = {"cell": cell, "rep": rep, "kind": kind, "valid": ok, "raw": raw}; results.append(rec)
        # preserve raw evidence per run
        with open(os.path.join(args.out, "run_%04d.json" % idx), "w") as f: json.dump(rec, f, indent=1, sort_keys=True)
    # counts: expected vs actual vs valid; missing cells
    missing = expected - len(results)
    summary = {"expected": expected, "actual": len(results), "valid": valid, "invalid": len(results) - valid, "missing": missing,
               "all_valid": valid == expected and len(results) == expected}
    with open(os.path.join(args.out, "results.json"), "w") as f: json.dump({"summary": summary, "runs": results}, f, indent=1, sort_keys=True)
    # matrix manifest
    manifest["summary"] = summary; manifest["executed"] = [{"family": r["cell"]["family"], "claim_name": r["cell"]["claim_name"], "rep": r["rep"], "valid": r["valid"]} for r in results]
    with open(os.path.join(args.out, "matrix_manifest.json"), "w") as f: json.dump(manifest, f, indent=1, sort_keys=True)
    print(json.dumps(summary, indent=1))
    return 0 if summary["all_valid"] else 1

if __name__ == "__main__":
    sys.exit(main())
