#!/usr/bin/env python3
"""G8 benchmark runner: executes BENCHMARK_MANIFEST.json cells.

Commands are generated from the manifest only. Per run: warmup reps
(discarded, still integrity-checked) + measured reps, wall-clock +
direct-child rusage deltas, content-hash (xxh3_128) output validation, path evidence
(DPL report / pidfile), one JSONL record per run (WO §41 schema).
Section batches run sequentially; order shuffled by --seed.
Stage0 binaries are invoked directly from the in-repo stage0/ tree
(landed byte-for-byte from acdfa285 by Track 2B of
WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1; build with the
stage0 Makefiles into the tree or point $G8_STAGE0_SRC at a built
copy).  $G8_STAGE0_SRC overrides; the legacy extracted-tree default
/tmp/opencode/g8-stage0-src/stage0 is the last-resort fallback.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import random
import re
import resource
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def _load_resource_guard():
    _spec = importlib.util.spec_from_file_location(
        "_g8_resource_guard", os.path.join(HERE, "resource_guard.py"))
    _mod = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(_mod)
    return _mod


_rg = _load_resource_guard()
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
FRUN = os.path.join(REPO, "frun.bash")
BURNWRAP = os.path.join(HERE, "payloads", "burnwrap")
_REPO_STAGE0 = os.path.join(REPO, "stage0")
STAGE0_SRC = os.environ.get(
    "G8_STAGE0_SRC",
    _REPO_STAGE0 if os.path.isdir(_REPO_STAGE0)
    else "/tmp/opencode/g8-stage0-src/stage0")
def _is_tmpfs(path):
    """True if `path` resolves under a tmpfs mount (via /proc/mounts;
    os.statvfs does not expose f_type)."""
    try:
        best = None
        for line in open("/proc/mounts"):
            parts = line.split()
            if len(parts) < 3:
                continue
            mnt, fstype = parts[1], parts[2]
            if path == mnt or path.startswith(mnt.rstrip("/") + "/"):
                if best is None or len(mnt) > len(best[0]):
                    best = (mnt, fstype)
        return best is not None and best[1] == "tmpfs"
    except OSError:
        return False


def _default_fixture_dir():
    """Inputs live on tmpfs (RAM) whenever available so disk/ZFS
    decompression cannot enter the measurement (owner direction, G8):
    $G8_FIXTURE_DIR wins, else the first tmpfs mount among
    /dev/shm, /tmp, else ~/g8-bench-inputs (labelled in env.json)."""
    env = os.environ.get("G8_FIXTURE_DIR")
    if env:
        return env
    for cand in ("/dev/shm/g8-bench-inputs", "/tmp/g8-bench-inputs"):
        if _is_tmpfs(os.path.dirname(cand)):
            return cand
    return os.path.expanduser("~/g8-bench-inputs")


FIXDIR = _default_fixture_dir()

# Input-placement fixture dirs (Tier-2 prep): "tmpfs" is the historical
# default; "block" is identical bytes on block storage, selected per
# cell by manifest input_placement. $G8_FIXTURE_DIR_BLOCK wins, else
# ~/g8-bench-inputs-block (not tmpfs by construction on a normal host;
# the per-run record carries fixture_fs_tmpfs so a mis-pointed dir is
# visible in evidence, never silent).
FIXDIRS = {
    "tmpfs": FIXDIR,
    "block": os.environ.get("G8_FIXTURE_DIR_BLOCK")
             or os.path.expanduser("~/g8-bench-inputs-block"),
}

# Sizes come ONLY from the manifest (single source of truth). A private
# copy here drifted once (large stayed 4GiB while the manifest said
# 10GiB; fixtures were generated at 4GiB and every large-cell rate was
# inflated 2.5x) — caught by fixture-size assertion in fixture_path.
SIZES = {}


# --- content hashing (FULLDRY change, 2026-12-26) -------------------------
# Purpose is accidental-corruption CHANGE DETECTION on locally generated
# fixtures/outputs, not adversarial resistance. XXH3-128 (py-xxhash, else
# `xxhsum -H3`, else sha256 fallback) measures 5.8 GB/s here vs 0.5 GB/s
# for the old Python-loop sha256 — the old code re-hashed ~54 GiB of
# fixtures on EVERY runner invocation (~116 s of pure overhead per batch,
# measured in the FULLDRY smoke cells). Fixture hashes are now cached in
# a sidecar keyed by (dev, ino, size, mtime_ns): stat-verified reuse is
# free, and entries are recomputed only on stat mismatch, when older
# than G8_HASH_SPOTCHECK_S (default 3600 s — the periodic spot-check),
# or when G8_FIXTURE_REHASH=1 forces it. The active algorithm is recorded
# in env.json ("hash_alg") so mixed-algorithm campaigns are detectable;
# recorded hex values are NOT comparable across algorithms.
try:
    import xxhash as _xxhash
except Exception:
    _xxhash = None
import shutil as _shutil

if _xxhash is not None:
    HASH_ALG = "xxh3_128"

    def _new_hasher():
        return _xxhash.xxh3_128()
elif _shutil.which("xxhsum"):
    HASH_ALG = "xxh3_64"  # `xxhsum -H3` = XXH3-64 (16 hex, "XXH3_" prefix stripped)

    def _new_hasher():
        return None  # CLI path in hash_file
else:
    HASH_ALG = "sha256"

    def _new_hasher():
        return hashlib.sha256()

HASH_SPOTCHECK_S = float(os.environ.get("G8_HASH_SPOTCHECK_S", "3600"))
FIXTURE_REHASH = os.environ.get("G8_FIXTURE_REHASH", "") == "1"


def hash_file(path):
    """Streaming content hash of a file (fresh computation, no cache)."""
    h = _new_hasher()
    if h is None:  # xxhsum CLI fallback (XXH3-64, "XXH3_" prefix stripped)
        out = subprocess.run(["xxhsum", "-H3", path], capture_output=True,
                             text=True, check=True).stdout
        return out.split()[0].removeprefix("XXH3_")
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def hash_file_cached(path):
    """Fixture hash with stat-keyed sidecar cache (see header comment)."""
    st = os.stat(path)
    sidecar = path + ".hashcache.json"
    now = time.time()
    cached = None
    try:
        cached = json.load(open(sidecar))
    except Exception:
        cached = None
    if (cached and not FIXTURE_REHASH
            and cached.get("alg") == HASH_ALG
            and cached.get("dev") == st.st_dev
            and cached.get("ino") == st.st_ino
            and cached.get("size") == st.st_size
            and cached.get("mtime_ns") == st.st_mtime_ns
            and now - float(cached.get("computed_at", 0)) < HASH_SPOTCHECK_S):
        return cached["hex"]
    hexv = hash_file(path)
    if cached and cached.get("alg") == HASH_ALG and cached.get("hex") != hexv:
        print(f"WARNING: hash spot-check MISMATCH for {path}: "
              f"cached={cached.get('hex')} recomputed={hexv}", flush=True)
    try:
        tmp = sidecar + ".tmp"
        with open(tmp, "w") as f:
            json.dump({"alg": HASH_ALG, "hex": hexv, "dev": st.st_dev,
                       "ino": st.st_ino, "size": st.st_size,
                       "mtime_ns": st.st_mtime_ns, "computed_at": now}, f)
        os.replace(tmp, sidecar)
    except OSError:
        pass
    return hexv


def _analytic_hash_cache():
    try:
        return json.load(open(os.path.join(FIXDIR, ".analytic-hashcache.json")))
    except Exception:
        return {}


def hash_analytic_blocks(block, nblocks):
    """(input_hash, upper_hash) of block*nblocks, sidecar-cached.

    Cache key includes an xxh3/sha fingerprint of the 1 MiB generator
    block itself, so a gen_block() change invalidates entries."""
    fp_h = _new_hasher()
    if fp_h is None:
        fp = subprocess.run(["xxhsum", "-H3"], input=block,
                            capture_output=True, check=True).stdout
        fp = fp.split()[0].removeprefix("XXH3_")
    else:
        fp_h.update(block)
        fp = fp_h.hexdigest()
    key = f"{fp}:{nblocks}"
    cache = _analytic_hash_cache()
    ent = cache.get(key)
    now = time.time()
    if (ent and not FIXTURE_REHASH and ent.get("alg") == HASH_ALG
            and now - float(ent.get("computed_at", 0)) < HASH_SPOTCHECK_S):
        return ent["in"], ent["upper"]
    up = block.upper()
    hi, hu = _new_hasher(), _new_hasher()
    if hi is None:  # xxhsum CLI fallback: stream the repetition via stdin
        def _cli_blocks(b):
            p = subprocess.Popen(["xxhsum", "-H3"], stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE)
            for _ in range(nblocks):
                p.stdin.write(b)
            p.stdin.close()
            return p.stdout.read().decode().split()[0].removeprefix("XXH3_")
        ih, uh = _cli_blocks(block), _cli_blocks(up)
    else:
        for _ in range(nblocks):
            hi.update(block)
            hu.update(up)
        ih, uh = hi.hexdigest(), hu.hexdigest()
    cache[key] = {"alg": HASH_ALG, "in": ih, "upper": uh, "computed_at": now}
    try:
        tmp = os.path.join(FIXDIR, ".analytic-hashcache.json.tmp")
        with open(tmp, "w") as f:
            json.dump(cache, f)
        os.replace(tmp, os.path.join(FIXDIR, ".analytic-hashcache.json"))
    except OSError:
        pass
    return ih, uh


def gen_block(workload):
    if workload == "W1":
        return b"".join(b"l%014d\n" % i for i in range(65536))  # 1 MiB
    if workload == "W2":
        out = []
        for i in range(8192):
            base = b'{"i":%d,"s":"' % i
            rec = base + b"x" * (128 - len(base) - 3) + b'"}\n'
            assert len(rec) == 128, len(rec)
            out.append(rec)
        return b"".join(out)  # 1 MiB
    if workload == "W3":
        out = []
        for i in range(1024):
            base = b'{"i":%d,"payload":"' % i
            rec = base + b"y" * (1024 - len(base) - 3) + b'"}\n'
            assert len(rec) == 1024, len(rec)
            out.append(rec)
        return b"".join(out)  # 1 MiB
    raise ValueError(workload)


def _ml_block_bytes(variant, fixdir=None):
    """One deterministic 65536-record ML block via the established
    generator (python/benchmarks/ml/ml_data_gen.py, seed 42)."""
    ml_dir = os.path.join(REPO, "python", "benchmarks", "ml")
    if ml_dir not in sys.path:
        sys.path.insert(0, ml_dir)
    from ml_data_gen import generate_data
    block_path = os.path.join(fixdir or FIXDIR, f".block-{variant}.jsonl")
    if not (os.path.exists(block_path) and os.path.getsize(block_path) > 0):
        # Generate to a private temp then atomically replace: an
        # interrupted generate_data() must not leave a partial block
        # that later looks complete (size>0).
        tmp = f"{block_path}.tmp.{os.getpid()}"
        generate_data(tmp, 65536, variant=variant)
        os.replace(tmp, block_path)
    return open(block_path, "rb").read()


def fixture_path(workload, size_class, fixdir=None):
    """Deterministic block-repeat fixture; returns path. fixdir selects
    the input-placement dir (default: tmpfs FIXDIR)."""
    fixdir = fixdir or FIXDIR
    os.makedirs(fixdir, exist_ok=True)
    if workload.startswith("ML-"):
        variant = workload.split("-", 1)[1].lower()
        path = os.path.join(fixdir, f"{workload}-{size_class}.bin")
        want = SIZES[size_class]
        if os.path.exists(path) and os.path.getsize(path) == want:
            return path
        block = _ml_block_bytes(variant, fixdir)
        with open(path, "wb") as f:
            remaining = want
            while remaining > 0:
                f.write(block[:remaining])
                remaining -= len(block)
        assert os.path.getsize(path) == want
        return path
    eff = "W2" if workload == "W4" else workload
    path = os.path.join(fixdir, f"{eff}-{size_class}.bin")
    want = SIZES[size_class]
    block = gen_block(eff)
    assert want % len(block) == 0
    if os.path.exists(path) and os.path.getsize(path) == want:
        return path
    with open(path, "wb") as f:
        for _ in range(want // len(block)):
            f.write(block)
    got = os.path.getsize(path)
    assert got == want, f"fixture {path}: wrote {got} bytes, want {want}"
    return path


def fixture_hashes(workload, size_class, fixdir=None):
    """(input_sha, upper_sha) computed streaming over the block pattern
    (block-aligned, so blockwise transforms are exact)."""
    if workload.startswith("ML-"):
        p = fixture_path(workload, size_class, fixdir)
        h = hash_file_cached(p)
        return h, h
    eff = "W2" if workload == "W4" else workload
    block = gen_block(eff)
    n = SIZES[size_class] // len(block)
    return hash_analytic_blocks(block, n)


def env_snapshot():
    def read(p):
        try:
            return open(p).read().strip()
        except OSError:
            return None
    snap = {
        "hash_alg": HASH_ALG,
        "fixture_dir": FIXDIR,
        "fixture_fs_tmpfs": _is_tmpfs(FIXDIR),
        "uname": " ".join(os.uname()),
        "cmdline_fake4": "numa=fake=4" in (read("/proc/cmdline") or ""),
        "node_online": read("/sys/devices/system/node/online"),
        "node_distance": read("/sys/devices/system/node/distance"),
        "cpus": read("/proc/cpuinfo") and sum(
            1 for l in open("/proc/cpuinfo") if l.startswith("processor")),
        "cpu_model": next((l.split(":", 1)[1].strip()
                           for l in open("/proc/cpuinfo")
                           if l.startswith("model name")), None),
        "meminfo_kb": {l.split(":")[0]: int(l.split(":")[1].split()[0])
                       for l in open("/proc/meminfo")
                       if l.split(":")[0] in ("MemTotal", "MemAvailable",
                                              "SwapTotal", "SwapFree")},
        "numa_balancing": read("/proc/sys/kernel/numa_balancing"),
        "loadavg": open("/proc/loadavg").read().strip(),
        "governor": read("/sys/devices/system/cpu/cpu0/cpufreq/"
                         "scaling_governor"),
        "thp_enabled": read("/sys/kernel/mm/transparent_hugepage/enabled"),
        "thp_shmem_enabled": read(
            "/sys/kernel/mm/transparent_hugepage/shmem_enabled"),
        "thp_defrag": read("/sys/kernel/mm/transparent_hugepage/defrag"),
        "source_commit": open(os.path.join(REPO, ".git/HEAD")).read().strip()[:12]
        if os.path.exists(os.path.join(REPO, ".git/HEAD")) else None,
    }
    try:
        subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                       capture_output=True, text=True, timeout=10)
        snap["source_commit"] = subprocess.run(
            ["git", "-C", REPO, "rev-parse", "HEAD"],
            capture_output=True, text=True, timeout=10).stdout.strip()
    except Exception:
        pass
    try:
        snap["numactl_hardware"] = subprocess.run(
            ["numactl", "--hardware"], capture_output=True, text=True,
            timeout=15).stdout
    except Exception as e:
        snap["numactl_hardware"] = f"unavailable: {e}"
    return snap


def rusage_delta(a, b):
    return {
        "user_cpu_ns": int((b.ru_utime - a.ru_utime) * 1e9),
        "system_cpu_ns": int((b.ru_stime - a.ru_stime) * 1e9),
        "minor_faults": b.ru_minflt - a.ru_minflt,
        "major_faults": b.ru_majflt - a.ru_majflt,
        "voluntary_context_switches": b.ru_nvcsw - a.ru_nvcsw,
        "involuntary_context_switches": b.ru_nivcsw - a.ru_nivcsw,
        "peak_rss_kb_children": b.ru_maxrss,
    }


PY_PAYLOADS = {
    "W1": "lambda b: bytes(b.data).upper()",
    "W2": "_json_sum",
    "W3": "_json_sum",
    "W4": "_burn",
}

PY_DRIVER_TMPL = '''\
import json, sys
sys.path.insert(0, %(repo)r + "/python")
import forkrun

def _upper(b):
    return bytes(b.data).upper()

def _json_sum(b):
    d = bytes(b.data)
    s = 0
    for line in d.splitlines():
        if line.strip():
            s += len(json.loads(line).get("s", json.loads(line).get("payload", "")))
    return d

def _burn(b):
    d = bytes(b.data)
    for _line in d.splitlines():
        s = 0
        for i in range(300):
            s += i * i
    return d

_payload = {"W1": _upper, "W2": _json_sum, "W3": _json_sum,
            "W4": _burn}.get(%(workload)r, _upper)
_plugin = %(plugin)r
def _discard_fn(b):
    return None
_mode = %(frontend)r
_src = %(src)r
_cat = None
if %(pipe)r:
    # Pipe-input mode: feed the fixture through a real pipe via cat.
    # Producer starts before the timed region; map/stream consumption
    # (which waits for pipe EOF) is inside it. Pipe sized to 1MiB like
    # frun's own stdin resize so the producer is not the bottleneck
    # beyond the kernel pipe copy itself.
    import os as _os, subprocess as _sp, fcntl as _fc
    _r, _w = _os.pipe()
    try:
        _fc.fcntl(_w, _fc.F_SETPIPE_SZ, 1048576)
    except Exception:
        pass
    _cat = _sp.Popen(["cat", _src], stdout=_w)
    _os.close(_w)
    _src = _r
import time as _time
_t0 = _time.perf_counter_ns()
if _plugin:
    _out = forkrun.map(_plugin, _src, mode="plugin", nodes=%(nodes)r,
                       workers=%(workers)d, dpl=%(dpl)r,
                       dpl_nodes=%(dpl_nodes)r, dpl_q=%(q)r,
                       dpl_numa_blind=%(blind)r, dpl_zero_copy=%(zc)r, dpl_pread_only=%(pread)r, order="index")
    _data = b"".join(bytes(_x) for _x in _out)
elif %(discard)r:
    _out = forkrun.map(_discard_fn, _src, nodes=%(nodes)r,
                       workers=%(workers)d, dpl=%(dpl)r,
                       dpl_nodes=%(dpl_nodes)r, dpl_q=%(q)r,
                       dpl_numa_blind=%(blind)r, dpl_zero_copy=%(zc)r, dpl_pread_only=%(pread)r, order="index")
    _data = b"".join(bytes(_x) for _x in _out)
elif _mode == "python-locked":
    _out = forkrun.map(_payload, _src, nodes=%(nodes)r, workers=%(workers)d,
                       dpl=%(dpl)r, dpl_nodes=%(dpl_nodes)r,
                       dpl_q=%(q)r, dpl_numa_blind=%(blind)r, dpl_zero_copy=%(zc)r, dpl_pread_only=%(pread)r, order="index")
    _data = b"".join(bytes(_x) for _x in _out)
else:
    _data = b"".join(bytes(_x) for _x in forkrun.stream(
        _payload, _src, nodes=%(nodes)r, workers=%(workers)d,
        dpl=%(dpl)r, dpl_nodes=%(dpl_nodes)r, dpl_q=%(q)r,
                       dpl_numa_blind=%(blind)r, dpl_zero_copy=%(zc)r, dpl_pread_only=%(pread)r, order="index"))
if _cat is not None:
    _cat.wait()
    _os.close(_src)
print("G8_MAP_NS=%%d" %% (_time.perf_counter_ns() - _t0), flush=True)
open(%(out)r, "wb").write(_data)
'''


def bash_command(cell, inp, out_path, report_path, pidf, plugins=None, pipe_input=False):
    env = dict(os.environ)
    parts = [f"source {FRUN}"]
    extra = ["FORKRUN_TEST_INGEST_PIDFILE"]
    if cell["mode"] == "dpl":
        env.update({
            "FORKRUN_NUMA_INGEST": "distributed-pwrite-lazy",
            "FORKRUN_NUMA_INGEST_NODES": ",".join(
                str(n) for n in cell["selected_nodes"]),
            "FORKRUN_NUMA_INGEST_CLAIM": str(cell["q_bytes"]),
            "FORKRUN_NUMA_INGEST_REPORT": report_path,
        })
        extra += ["FORKRUN_NUMA_INGEST", "FORKRUN_NUMA_INGEST_NODES",
                  "FORKRUN_NUMA_INGEST_CLAIM", "FORKRUN_NUMA_INGEST_REPORT"]
        if cell.get("placement") == "blind":
            env["FORKRUN_NUMA_BLIND"] = "1"
            extra += ["FORKRUN_NUMA_BLIND"]
        if cell.get("zero_copy"):
            env["FORKRUN_NUMA_INGEST_ZC"] = "1"
            extra += ["FORKRUN_NUMA_INGEST_ZC"]
        if cell.get("pin_only") and EPERM_SHIM:
            env["LD_PRELOAD"] = EPERM_SHIM + (
                ":" + env["LD_PRELOAD"] if env.get("LD_PRELOAD") else "")
    args = [f"--nodes=@{cell['global_nodes']}"]  # explicit even for UMA=1:
    # bare `frun` would auto-detect the fake-NUMA topology (not UMA)
    args += ["-k", "-j", str(cell["workers"])]
    if cell.get("placement") == "blind":
        args.append("--dpl-numa-blind")
    if cell.get("zero_copy"):
        args.append("--dpl-zero-copy")
    if cell.get("pread_only"):
        args.append("--dpl-pread")
    if cell.get("payload_kind") == "plugin":
        # C plugin: dlopen'ed in workers, zero argv/fork-per-batch tax.
        # -l 1000 mirrors the ML bench batch-lines class.
        so = (plugins or {})[cell["plugin_fn"]]
        args += ["-C", f"{so}:{cell['plugin_fn']}", "-l", "1000"]
        payload = ""  # -C replaces the command entirely
    elif cell.get("payload_kind") == "discard":
        # builtin no-op with -s splice delivery: no fork, no argv, no
        # output records (ingest+dispatch ceiling probe).
        args.append("-s")
        payload = ":"
    elif cell["workload"] == "W4":
        args.append("-s")
        payload = BURNWRAP
    else:
        # -s stdin echo: large batches, ingest-limited (the argv printf
        # pattern is dispatch-bound at ~90MB/s, measured in spike).
        # All modes share the same spill source handling here.
        args.append("-s")
        payload = "cat"
    # payload is inserted RAW as shell words: frun payload semantics are
    # argv-style (printf '%s\\n' = command + format arg). Quoting it as a
    # single word makes frun look for a command literally named
    # "printf %s\\n" (rc=127, measured).
    _frun_cmd = (f"FORKRUN_EXTRA_VARS={shlex_quote(' '.join(extra))} "
                 f"FORKRUN_TEST_INGEST_PIDFILE={pidf} "
                 f"frun {' '.join(args)} {payload}")
    if pipe_input:
        # Pipe-input baseline: cat producer -> frun stdin (real pipe).
        parts.append(f"cat {inp} | {_frun_cmd} > {out_path}")
    else:
        parts.append(f"{_frun_cmd} < {inp} > {out_path}")
    return ["bash", "-c", "; ".join(parts)], env


def shlex_quote(s):
    return "'" + s.replace("'", "'\\''") + "'"


def py_command(cell, inp, out_path, pidf, drivers_dir, plugins=None,
               report_path=None, pipe_input=False):
    driver = os.path.join(drivers_dir, cell["benchmark_id"] + ".py")
    nodes = "1" if cell["global_nodes"] == 1 else f"@{cell['global_nodes']}"
    dpl_nodes = "" if cell["selected_nodes"] == list(range(cell["global_nodes"])) \
        else ",".join(str(n) for n in cell["selected_nodes"])
    plugin_spec = None
    if cell.get("payload_kind") in ("plugin", "plugin_cleanroom"):
        plugin_spec = f"{(plugins or {})[cell['plugin_fn']]}:{cell['plugin_fn']}"
    with open(driver, "w") as f:
        f.write(PY_DRIVER_TMPL % {
            "repo": REPO, "workload": cell["workload"],
            "payload": PY_PAYLOADS.get(cell["workload"], "_upper"),
            "frontend": cell["frontend"], "src": inp, "out": out_path,
            "nodes": nodes, "workers": cell["workers"],
            "dpl": cell["mode"] == "dpl", "dpl_nodes": dpl_nodes,
            "blind": cell.get("placement") == "blind",
            "zc": bool(cell.get("zero_copy")),
            "pread": bool(cell.get("pread_only")),
            "q": str(cell["q_bytes"]) if cell["q_bytes"] else "",
            "plugin": plugin_spec,
            "discard": cell.get("payload_kind") == "discard",
            "pipe": bool(pipe_input),
        })
    env = dict(os.environ)
    env["FORKRUN_TEST_INGEST_PIDFILE"] = pidf
    if cell["mode"] == "dpl" and report_path:
        # DPL report evidence for in-process cells too (the ingest
        # child inherits env; fr_dist_report_path falls back to
        # getenv under the Python substrate).  Placement attestation
        # for blind cells rides in this report.
        env["FORKRUN_NUMA_INGEST_REPORT"] = report_path
    if cell.get("payload_kind") == "plugin_cleanroom":
        # Lean-parent exec path: workers fork from the C launcher
        # (~3MB RSS), not from this Python driver.
        env["FORKRUN_CLEANROOM"] = "1"
        env["FORKRUN_CLEANROOM_NUMA"] = "1"
    if cell.get("pin_only") and EPERM_SHIM:
        env["LD_PRELOAD"] = EPERM_SHIM + (
            ":" + env["LD_PRELOAD"] if env.get("LD_PRELOAD") else "")
    return [sys.executable, driver], env


def stage0_command(cell, inp, json_out):
    nodes_csv = ",".join(str(n) for n in cell["selected_nodes"])
    if cell["stage0_variant"] in ("uma_direct", "lazy", "serial_madvise",
                                  "pipeline_madvise"):
        binary = os.path.join(
            STAGE0_SRC, "dist_ingest/prefault_pipeline/prefault_pipeline")
        argv = [binary, "--mode", cell["stage0_variant"],
                "--slot-size", "2097152", "--slots-per-node", "2",
                "--nodes", nodes_csv, "--json-out", json_out,
                "--integrity-mode", cell.get("integrity_mode") or "full"]
    else:
        dest, prep = cell["stage0_variant"].split("_", 1)
        binary = os.path.join(
            STAGE0_SRC,
            "dist_ingest/prefault_pipeline/distributed_faa/distributed_faa")
        qlabel = {262144: "256K", 1048576: "1M", 4194304: "4M",
                  524288: "512K", 2097152: "2M"}[cell["q_bytes"]]
        argv = [binary, "--dest", dest, "--prep", prep,
                "--claim-size", qlabel, "--nodes", nodes_csv,
                "--json-out", json_out,
                "--integrity-mode", cell.get("integrity_mode") or "full"]
    return argv


def _descendants(root):
    ppid = {}
    try:
        names = os.listdir("/proc")
    except OSError:
        return []
    for n in names:
        if not n.isdigit():
            continue
        try:
            parts = open(f"/proc/{n}/stat").read().rsplit(") ", 1)[-1].split()
            ppid[int(n)] = int(parts[1])
        except Exception:
            continue
    out, frontier, seen = [], [root], {root}
    while frontier:
        nxt = []
        for p in frontier:
            for pid, pp in ppid.items():
                if pp == p and pid not in seen:
                    seen.add(pid)
                    out.append(pid)
                    nxt.append(pid)
        frontier = nxt
    return out


def _proc_snapshot(pid):
    """Read-only /proc snapshot for a timed-out worker/helper process."""
    snap = {"pid": pid}
    try:
        stat = open(f"/proc/{pid}/stat").read().rsplit(") ", 1)[-1].split()
        # Fields after comm/state: [0]=state(3), [1]=ppid(4), ...
        # [17]=num_threads(20), [19]=starttime(22).
        snap["state"] = stat[0]
        snap["ppid"] = int(stat[1])
        snap["threads"] = int(stat[17])
        snap["starttime"] = int(stat[19])
    except Exception:
        pass
    for key, path in (("comm", f"/proc/{pid}/comm"),
                      ("wchan", f"/proc/{pid}/wchan"),
                      ("cmdline", f"/proc/{pid}/cmdline")):
        try:
            raw = open(path, "rb").read()
            snap[key] = (raw.replace(b"\x00", b" ").decode(
                "utf-8", "replace").strip() if key == "cmdline"
                else raw.decode("utf-8", "replace").strip())
        except Exception:
            pass
    try:
        snap["fd_count"] = len(os.listdir(f"/proc/{pid}/fd"))
    except Exception:
        pass
    return snap


def _read_proc_starttime(pid):
    try:
        parts = open(f"/proc/{pid}/stat").read().rsplit(") ", 1)[-1].split()
        return int(parts[19])
    except Exception:
        return None


def _pin_pidfd(pid, starttime):
    """Pin a process identity with pidfd_open + starttime verification.

    Returns a pidfd only when the process at `pid` still has the
    snapshot's starttime; None when unavailable/already gone/changed.
    """
    opener = getattr(os, "pidfd_open", None)
    if opener is None or starttime is None:
        return None
    try:
        fd = opener(pid, 0)
    except OSError:
        return None
    if _read_proc_starttime(pid) != starttime:
        try:
            os.close(fd)
        except OSError:
            pass
        return None
    return fd


def _signal_pinned_process(pid, starttime, pidfd, sig):
    """Signal only the pinned process instance.

    Preferred path: signal.pidfd_send_signal on a pidfd opened before
    the process exited (immune to PID reuse). Fallback when pidfd is
    unavailable: starttime check followed by os.kill — VERIFIED
    BEST-EFFORT, not atomic (a tiny PID-reuse race remains between the
    check and kill). Refuses to signal when no identity is available.
    """
    import signal as _signal
    if pidfd is not None:
        sender = getattr(_signal, "pidfd_send_signal", None)
        if sender is not None:
            try:
                sender(pidfd, sig)
                return True
            except ProcessLookupError:
                return False
            except OSError:
                pass  # fall through to verified fallback
    if starttime is None:
        return False
    if _read_proc_starttime(pid) != starttime:
        return False
    try:
        os.kill(pid, sig)
        return True
    except OSError:
        return False


def _run_timed(argv, env, timeout_s, stderr_fh, capture_stdout=False):
    """Run one cell subprocess with protocol-principle unwind on timeout
    (EOF_PROTOCOL §2: abort blast wakes every waiter). On timeout:
    snapshot descendants (state/cmdline/threads/fds/starttime) + stderr
    tail, pin process identities with pidfd/starttime, SIGINT the driver
    (forkrun's own signal handling publishes the abort and unwinds the
    pipeline), grace 10 s, then SIGKILL exact pinned process identities
    still alive. Never kills a process group. Preferred cleanup uses
    pidfd+pidfd_send_signal; when pidfd is unavailable the fallback is
    starttime-verified best-effort (tiny check/kill race acknowledged).
    Returns (rc, evidence, stdout_text)."""
    import signal as _signal
    proc = subprocess.Popen(
        argv, env=env,
        stdout=subprocess.PIPE if capture_stdout else subprocess.DEVNULL,
        stderr=stderr_fh, cwd=REPO, text=capture_stdout)
    ev = {}
    try:
        out_text, _ = proc.communicate(timeout=timeout_s)
        return proc.returncode, ev, (out_text or "")
    except subprocess.TimeoutExpired:
        pass
    desc = _descendants(proc.pid)
    ev["timeout_descendants"] = desc
    snaps = ([_proc_snapshot(proc.pid)]
             + [_proc_snapshot(p) for p in desc])
    root_snap = snaps[0]
    root_fd = _pin_pidfd(proc.pid, root_snap.get("starttime"))
    root_snap["pidfd_pinned"] = root_fd is not None
    pinned = {}
    for snap in snaps[1:]:
        pid = snap["pid"]
        fd = _pin_pidfd(pid, snap.get("starttime"))
        snap["pidfd_pinned"] = fd is not None
        pinned[pid] = (fd, snap.get("starttime"))
    ev["timeout_snapshot"] = snaps[:65]
    ev["timeout_pidfd_pinned"] = ([proc.pid] if root_fd is not None else []) \
        + [p for p, (fd, _st) in pinned.items() if fd is not None]
    stderr_name = getattr(stderr_fh, "name", None)
    try:
        if stderr_name:
            stderr_fh.flush()
            with open(stderr_name, "rb") as _ef:
                _ef.seek(0, os.SEEK_END)
                _sz = _ef.tell()
                _ef.seek(max(0, _sz - 8000))
                ev["timeout_stderr_tail"] = _ef.read().decode(
                    "utf-8", "replace")
    except Exception:
        pass
    _signal_pinned_process(proc.pid, root_snap.get("starttime"), root_fd,
                           _signal.SIGINT)
    try:
        rc = proc.wait(timeout=10)
        ev["unwind"] = "sigint-graceful"
    except subprocess.TimeoutExpired:
        _signal_pinned_process(proc.pid, root_snap.get("starttime"),
                               root_fd, _signal.SIGKILL)
        rc = proc.wait(timeout=10)
        ev["unwind"] = "sigkill-after-grace"
    if root_fd is not None:
        try:
            os.close(root_fd)
        except OSError:
            pass
    leaked = []
    for pid in desc:
        fd, starttime = pinned.get(pid, (None, None))
        try:
            if _signal_pinned_process(pid, starttime, fd, _signal.SIGKILL):
                leaked.append(pid)
        finally:
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
    if leaked:
        ev["killed_leaked_descendants"] = leaked
    return rc, ev, ""


def run_one(cell, rep_kind, rep_idx, ctx):
    out_path = os.path.join(ctx["tmp"], "out.bin")
    report_path = os.path.join(ctx["tmp"], "report.json")
    pidf = os.path.join(ctx["tmp"], "ingest.pid")
    json_out = os.path.join(ctx["tmp"], "stage0.json")
    for p in (out_path, report_path, pidf, json_out):
        try:
            os.remove(p)
        except OSError:
            pass
    _placement = cell.get("input_placement", "tmpfs")
    inp = ctx["fixtures"].get(
        (cell["workload"], cell["size_class"], _placement)) or \
        ctx["fixtures"][(cell["workload"], cell["size_class"])]
    _cache_drop = None
    if cell.get("cache_mode") == "cold":
        # Cold-cache arm: drop page cache BEFORE the timed region.
        # Failure is recorded in evidence, never silently warm.
        try:
            os.sync()
            with open("/proc/sys/vm/drop_caches", "w") as f:
                f.write("3")
            _cache_drop = "ok"
        except OSError as e:
            _cache_drop = f"failed: {e}"
    t0 = time.monotonic_ns()
    ru0 = resource.getrusage(resource.RUSAGE_CHILDREN)
    evidence = {"input_placement": _placement,
                "fixture_dir": os.path.dirname(inp),
                "fixture_fs_tmpfs": _is_tmpfs(os.path.dirname(inp)),
                "cache_mode": cell.get("cache_mode", "warm"),
                "cache_drop": _cache_drop,
                # Condition validity, separate from output integrity
                # (FULLDRY review fix): a cold cell whose cache drop
                # FAILED is a failed experimental condition, not cold
                # evidence — byte-exactness does not rescue it.
                "cache_drop_ok": (_cache_drop == "ok")
                if cell.get("cache_mode") == "cold" else None}
    try:
        evidence["cpu_freq_khz"] = int(open(
            "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq").read())
    except Exception:
        evidence["cpu_freq_khz"] = None
    try:
        evidence["loadavg1"] = float(open("/proc/loadavg").read().split()[0])
    except Exception:
        pass
    try:
        evidence["thermal_zone0_mc"] = int(open(
            "/sys/class/thermal/thermal_zone0/temp").read())
    except Exception:
        pass
    if cell["mode"] == "stage0":
        argv = stage0_command(cell, inp, json_out)
        with open(inp, "rb") as fin:
            proc = subprocess.run(argv, stdin=fin, capture_output=True,
                                  timeout=cell["timeout_s"])
        rc = proc.returncode
        raw = {}
        if os.path.exists(json_out):
            try:
                raw = json.load(open(json_out))
                if isinstance(raw, list):
                    raw = raw[0] if raw else {}
            except Exception:
                raw = {}
        evidence["stage0_raw_subset"] = {
            k: raw[k] for k in raw if any(s in k.lower() for s in
            ("elapsed", "throughput", "bps", "byte", "fault", "ctx",
             "cpu", "claim", "integrity", "rc", "failed", "mode", "layout"))
        } if isinstance(raw, dict) else {}
        # Cap the per-claim log (FULLDRY: uncapped embedding made one
        # stage0 runs.jsonl 255 MB — over GitHub's 100 MB file limit,
        # push rejected). Counters (claims_total/duplicates/missing)
        # are separate keys and stay exact; the log keeps first/last
        # 32 entries plus a digest of the full serialized log.
        _clog = evidence["stage0_raw_subset"].get("claims_log")
        if isinstance(_clog, list) and len(_clog) > 64:
            _full = json.dumps(_clog, sort_keys=True).encode()
            evidence["stage0_raw_subset"]["claims_log_sha256"] = \
                hashlib.sha256(_full).hexdigest()
            evidence["stage0_raw_subset"]["claims_log_total"] = len(_clog)
            evidence["stage0_raw_subset"]["claims_log"] = \
                _clog[:32] + _clog[-32:]
        integrity = rc == 0 and raw.get("failed") in (False, None, 0)
        out_sha = None
        out_bytes = None
    elif cell["mode"] == "mlbench":
        # Track 4 historical ML tier: thin wrapper around the verbatim
        # bench (see run_ml_bench_tier.py).  Headline metric is the
        # bench's own in-process map() timing (CSV lines_per_s),
        # recorded into evidence["mlbench"]; the generic rec below is
        # overridden from the light-plugin row.  Wrapper wall time is
        # metadata only (evidence + wall_ns), never the headline.
        _mlmode = "dpl" if "dpl-adapted" in cell.get("tags", []) else "aware"
        _wrapper = os.path.join(HERE, "run_ml_bench_tier.py")
        # Shared corpus dir across outdirs when G8_MLBENCH_TMPDIR is
        # set: bench corpus pregen (~20 min measured) is paid once per
        # tmpdir, not once per outdir (FULLDRY review fix — the smoke
        # gate only prepays Phase 2 if both use the same tmpdir).
        _mltmp = os.environ.get("G8_MLBENCH_TMPDIR") or \
            os.path.join(ctx["tmp"], "mlbench")
        try:
            os.makedirs(_mltmp, exist_ok=True)
        except OSError as e:
            raise SystemExit(_rg.io_error_diagnostic(_mltmp, e))
        _mlcsv = os.path.join(ctx["tmp"], "mlbench.csv")
        _mlsystem = cell.get("ml_system", "forkrun-plugin")
        argv = [sys.executable, _wrapper, "--mode", _mlmode,
                "--system", _mlsystem,
                "--tmpdir", _mltmp, "--csv", _mlcsv,
                "--records", str(_rg.ML_BENCH_RECORDS),
                "--workers", str(cell["workers"])]
        if _mlmode == "dpl":
            argv += ["--dpl-nodes",
                     "2" if "dpl-nodes2" in cell.get("tags", []) else "@4"]
        if cell.get("ml_variants"):
            argv += ["--variants", cell["ml_variants"]]
        with open(os.path.join(ctx["tmp"], "stderr.log"), "wb") as se:
            rc, ev_extra, out_text = _run_timed(
                argv, dict(os.environ), cell["timeout_s"] + 120, se,
                capture_stdout=True)
            evidence.update(ev_extra)
        _payload = {}
        for _line in (out_text or "").splitlines():
            if _line.startswith("MLTIER_JSON "):
                try:
                    _payload = json.loads(_line[len("MLTIER_JSON "):])
                except Exception:
                    _payload = {}
        evidence["mlbench"] = _payload
        _rows = _payload.get("rows") or []
        def _out_ok(r):
            # Bench notes carry "out=N/5000000 records" where the
            # system counts exactness (pool/executor raise internally
            # on mismatch and emit no row).  Payloads filter a small
            # fraction by design (bench's own contract); the G8
            # integrity bar is >=99% where the pattern exists.
            m = re.search(r"out=(\d+)/(\d+)", r.get("notes", ""))
            return (not m) or int(m.group(1)) >= 0.99 * int(m.group(2))
        # Variant-scoped cells (e.g. serial light-only) legitimately
        # produce fewer rows; the per-row out=N exactness bar below
        # still applies to every row emitted.
        _min_rows = 1 if cell.get("ml_variants") else \
            (4 if _mlsystem == "forkrun-plugin" else 3)
        integrity = (rc == 0 and len(_rows) >= _min_rows
                     and all(_out_ok(r) for r in _rows))
        out_sha = hash_file(_mlcsv) if os.path.exists(_mlcsv) else None
        out_bytes = os.path.getsize(_mlcsv) if os.path.exists(_mlcsv) else 0
    elif cell["frontend"] == "bash":
        argv, env = bash_command(cell, inp, out_path, report_path, pidf,
                                 ctx.get("plugins"),
                                 pipe_input=ctx.get("pipe_input", False))
        # _run_timed owns the deadline (cell timeout): snapshot +
        # stderr tail, SIGINT protocol unwind, grace, exact-PID SIGKILL.
        # A separate `timeout -s KILL` wrapper used to fire first and
        # destroyed both the diagnostic evidence and containment.
        with open(os.path.join(ctx["tmp"], "stderr.log"), "wb") as se:
            rc, ev_extra, _ = _run_timed(argv, env, cell["timeout_s"], se)
            evidence.update(ev_extra)
        evidence["dpl_report_present"] = os.path.exists(report_path)
        if evidence["dpl_report_present"]:
            try:
                evidence["dpl_report"] = json.load(open(report_path))
            except Exception:
                pass
        evidence["pidfile_present"] = os.path.exists(pidf)
        out_sha = hash_file(out_path) if os.path.exists(out_path) else None
        out_bytes = os.path.getsize(out_path) if os.path.exists(out_path) else 0
        if str(cell.get("validation", "")).startswith("self-consistent"):
            integrity = rc == 0
        else:
            integrity = rc == 0 and out_sha == ctx["expected"][
                (cell["workload"], cell["size_class"], cell["frontend"])]
    else:
        argv, env = py_command(cell, inp, out_path, pidf, ctx["drivers"],
                               ctx.get("plugins"), report_path,
                               pipe_input=ctx.get("pipe_input", False))
        with open(os.path.join(ctx["tmp"], "stderr.log"), "wb") as se:
            rc, ev_extra, out_text = _run_timed(
                argv, env, cell["timeout_s"] + 30, se, capture_stdout=True)
            evidence.update(ev_extra)
            # In-process map()/stream() timing (G8 measurement fix):
            # headline rates use MAP_NS when present (comparable to the
            # ML bench time_it(map)), wall time retained in wall_ns.
            import re as _re
            _m = _re.search(r"G8_MAP_NS=(\d+)", out_text or "")
            if _m:
                evidence["map_ns"] = int(_m.group(1))
        evidence["pidfile_present_dpl_evidence"] = os.path.exists(pidf)
        evidence["dpl_report_present"] = os.path.exists(report_path)
        if evidence["dpl_report_present"]:
            try:
                evidence["dpl_report"] = json.load(open(report_path))
            except Exception:
                pass
        out_sha = hash_file(out_path) if os.path.exists(out_path) else None
        out_bytes = os.path.getsize(out_path) if os.path.exists(out_path) else 0
        if str(cell.get("validation", "")).startswith("self-consistent"):
            integrity = rc == 0
        else:
            integrity = rc == 0 and out_sha == ctx["expected"][
                (cell["workload"], cell["size_class"], cell["frontend"])]
    wall_ns = time.monotonic_ns() - t0
    # Headline elapsed: in-process map() time when the driver reported
    # it (Python cells), else whole-subprocess wall (Bash cells).
    elapsed = evidence.get("map_ns") or wall_ns
    ru1 = resource.getrusage(resource.RUSAGE_CHILDREN)
    rec = {
        "benchmark_id": cell["benchmark_id"],
        "mode": cell["mode"], "frontend": cell["frontend"],
        "stage0_variant": cell["stage0_variant"],
        "prefault_mode": cell["prefault_mode"],
        "integrity_mode": cell.get("integrity_mode"),
        "workload": cell["workload"], "size_class": cell["size_class"],
        "input_bytes": cell["input_bytes"],
        "input_hash": ctx["hashes"][(cell["workload"], cell["size_class"])][0],
        "output_bytes": out_bytes, "output_hash": out_sha,
        "workers": cell["workers"],
        # Requested vs effective (FULLDRY review fix): frun.bash raises
        # -j to the node count when explicit nodes outnumber workers
        # (frun.bash worker reconciliation), so a bash w1@4 cell runs
        # 4 workers. Recorded derivation, not runtime attestation.
        "workers_requested": cell["workers"],
        "workers_effective": (max(cell["workers"], cell["global_nodes"])
                              if (cell["frontend"] == "bash"
                                  and cell["global_nodes"] > 1)
                              else cell["workers"]),
        "global_nodes": cell["global_nodes"],
        "placement": cell.get("placement", "aware"),
        "selected_nodes": cell["selected_nodes"], "q_bytes": cell["q_bytes"],
        "warmup_or_measured": rep_kind, "repetition": rep_idx,
        "elapsed_ns": elapsed, "wall_ns": wall_ns,
        "bytes_per_second": (cell["input_bytes"] * 1e9 // elapsed
                             if elapsed else None),
        "records_per_second": None,  # filled below when record size known
        **rusage_delta(ru0, ru1),
        "exit_status": rc, "integrity_status": bool(integrity),
        "evidence": evidence,
        "source_commit": ctx["source_commit"],
        "stage0_source_commit": ctx["stage0_commit"] if cell["mode"] == "stage0" else None,
        "artifact_hash": ctx["artifact_hash"],
    }
    if cell["mode"] == "mlbench":
        # Headline = bench's own in-process timing (light e2e row):
        # elapsed_ns reconstructed from its records/s median -- the
        # original measurement boundary, never wrapper wall time.
        _allrows = (evidence.get("mlbench") or {}).get("rows", [])
        _lrows = [r for r in _allrows
                  if "-light-" in r.get("name", "")
                  and r.get("name", "").endswith("%dw" % cell["workers"])]
        if not _lrows:
            _lrows = _allrows[:1]
        if _lrows and _lrows[0].get("lines_per_s") and \
                _lrows[0].get("input_bytes"):
            _lr = _lrows[0]
            rec["input_bytes"] = _lr["input_bytes"]
            rec["elapsed_ns"] = int(
                _rg.ML_BENCH_RECORDS / _lr["lines_per_s"] * 1e9)
            # lines_per_s [rec/s] * input_bytes/records [B/rec] = B/s.
            rec["bytes_per_second"] = _lr["lines_per_s"] * \
                _lr["input_bytes"] / _rg.ML_BENCH_RECORDS
    recsize = {"W1": 16, "W2": 128, "W3": 1024, "W4": 128}.get(cell["workload"])
    if recsize and elapsed:
        rec["records_per_second"] = (cell["input_bytes"] // recsize) * 1e9 // elapsed
    if cell.get("payload_kind") in ("plugin", "plugin_cleanroom") and ctx.get("plugins"):
        so = ctx["plugins"].get(cell["plugin_fn"])
        if so:
            try:
                rec["evidence"]["plugin_so_sha256"] = hash_file(so)[:16]
            except Exception:
                pass
    return rec


def stats(records):
    out = {}
    vals = sorted(r["bytes_per_second"] for r in records
                  if r["bytes_per_second"] is not None)
    if not vals:
        return out
    import statistics
    med = statistics.median(vals)
    mad = statistics.median([abs(v - med) for v in vals])
    out = {"n": len(vals), "median_Bps": med, "min_Bps": vals[0],
           "max_Bps": vals[-1], "mad_Bps": mad}
    return out


EPERM_SHIM = None  # built in main() when a pin_only cell is selected


def build_eperm_shim(outdir):
    """Compile diag/mempolicy_eperm_shim.c (pin-only arm). Fatal on
    failure: a pin_only cell without the shim would silently run as
    aware and corrupt the aware/pin-only/blind decomposition."""
    src = os.path.join(HERE, "diag", "mempolicy_eperm_shim.c")
    dst = os.path.join(outdir, "tmp", "mempolicy_eperm_shim.so")
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    r = subprocess.run(
        [_shutil.which("gcc") or _shutil.which("cc"), "-shared", "-fPIC",
         "-O2", "-o", dst, src, "-ldl"],
        capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        raise SystemExit(f"FATAL: EPERM shim build failed: {r.stderr[-400:]}")
    print(f"eperm shim -> {dst}", flush=True)
    return dst


def build_plugins(cells, outdir):
    """Compile ML C plugins (same flags as bench_ml_pipeline).
    Returns {fn: so_path} for every plugin_fn the selected cells need."""
    wanted = {}
    for c in cells:
        if c.get("payload_kind") in ("plugin", "plugin_cleanroom"):
            wanted[c["plugin_fn"]] = True
    if not wanted:
        return {}
    pdir = os.path.join(outdir, "plugins")
    os.makedirs(pdir, exist_ok=True)
    ml_dir = os.path.join(REPO, "python", "benchmarks", "ml")
    out = {}
    for fn in sorted(wanted):
        variant = fn.removeprefix("ml_process_")
        if fn.startswith("synth_"):
            # synthetic plugins: both entry points live in one .so
            src, extra = "ml_plugin_synth.c", []
            so_name = "ml_plugin_synth.so"
        elif variant == "medium_yyjson":
            src, extra = "ml_plugin_yyjson.c", ["yyjson.c"]
            so_name = "ml_plugin_yyjson.so"
        else:
            src, extra = f"ml_plugin_{variant}.c", []
            so_name = f"ml_plugin_{variant}.so"
        so_path = os.path.join(pdir, so_name)
        if not os.path.exists(so_path):
            cmd = ["gcc", "-O3", "-shared", "-fPIC", "-march=native",
                   "-I", os.path.join(REPO, "ring_loadables"),
                   "-o", so_path,
                   os.path.join(ml_dir, "plugins", src)] + \
                  [os.path.join(ml_dir, "plugins", e) for e in extra] + ["-lm"]
            proc = subprocess.run(cmd, capture_output=True, text=True,
                                  timeout=300)
            if proc.returncode != 0:
                raise RuntimeError(f"plugin build failed {fn}:\n{proc.stderr[-2000:]}")
        out[fn] = so_path
        print(f"plugin {fn} -> {so_path} {HASH_ALG}={hash_file(so_path)[:16]}…",
              flush=True)
    return out


def _load_runs_summary(runs_path):
    """Load done-set summary from runs.jsonl, recovering from crash-
    truncated appends (FULLDRY gapclose catch, round-8 correction).

    Recovery contract: the returned summary and the on-disk file
    must agree exactly — a record counted done must persist.
    - Tracks ACTUAL byte offsets (tell-before-line), never summed
      lengths: summing valid lengths and truncating there destroys
      valid trailing records after a mid-file corrupt line while
      the in-memory done-set still believes them (round-8 review
      P1, demonstrated by diag/test_runs_recovery.py).
    - Corruption confined to an EOF suffix: truncate at the first
      bad line's offset.
    - Valid records after a bad line: atomically rewrite the file
      with exactly the valid records (tmp + fsync + os.replace).
    - A valid final line without terminating newline gets one
      appended so future appends don't merge into it.
    """
    summary = {}
    valid_lines = []
    bad = 0
    first_bad_off = None
    valid_after_bad = False
    pos = 0
    with open(runs_path, "rb") as f:
        for line in f:
            off = pos
            pos += len(line)
            if not line.strip():
                continue
            try:
                r = json.loads(line)
            except Exception:
                bad += 1
                if first_bad_off is None:
                    first_bad_off = off
                continue
            if first_bad_off is not None:
                valid_after_bad = True
            summary.setdefault(r["benchmark_id"], []).append(r)
            valid_lines.append(line if line.endswith(b"\n") else line + b"\n")
    if bad:
        print(f"WARNING: {runs_path}: {bad} malformed line(s)",
              flush=True)
        if valid_after_bad:
            tmp = runs_path + ".recover.tmp"
            with open(tmp, "wb") as f:
                f.writelines(valid_lines)
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp, runs_path)
            print(f"WARNING: rewrote {runs_path} with "
                  f"{len(valid_lines)} valid record(s) (corruption was "
                  f"mid-file; valid trailing records preserved)",
                  flush=True)
        else:
            with open(runs_path, "r+b") as f:
                f.truncate(first_bad_off)
            print(f"WARNING: truncated corrupt tail at offset "
                  f"{first_bad_off}", flush=True)
    # Ensure newline separation before future appends.
    try:
        size = os.path.getsize(runs_path)
    except OSError:
        size = 0
    if size > 0:
        with open(runs_path, "rb") as f:
            f.seek(-1, os.SEEK_END)
            tail = f.read(1)
        if tail != b"\n":
            with open(runs_path, "ab") as f:
                f.write(b"\n")
            print(f"WARNING: appended missing newline terminator to "
                  f"{runs_path}", flush=True)
    return summary


def _runner_fd_preflight(cells):
    """Fail-fast FD budget check for the worst selected cell (same
    authoritative estimator as the Python frontend's _fdguard)."""
    path = os.path.join(REPO, "python", "forkrun", "_fdguard.py")
    try:
        spec = importlib.util.spec_from_file_location("_g8_fdguard", path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
    except Exception as e:
        return {"ok": False,
                "message": f"G8 runner fd preflight unavailable ({path}): {e}"}
    if not cells:
        return {"ok": True, "required": 0}
    def _nodes(c):
        return c.get("global_nodes") or 1
    worst = max(cells, key=lambda c: mod.estimate_required_fds(
        c.get("workers"), _nodes(c)))
    try:
        req = mod.check_fd_budget(worst.get("workers"), _nodes(worst),
                                  label="G8 runner")
    except RuntimeError as e:
        return {"ok": False, "message": str(e),
                "cell": worst.get("benchmark_id")}
    return {"ok": True, "required": req,
            "workers": worst.get("workers"),
            "nodes": _nodes(worst),
            "cell": worst.get("benchmark_id")}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--outdir", required=True)
    ap.add_argument("--section", choices=["production", "stage0", "all"],
                    default="all")
    ap.add_argument("--seed", type=int, default=20261210)
    ap.add_argument("--cooldown-s", type=float, default=1.0,  # FULLDRY: 5s sleep-dominated (65-82% wall); 2s A/B inside spread; C7a spot default 1s (discard-ceiling batches pass --cooldown-s 2; hour-1 decay probe confirms)
                    help="untimed sleep between runs (thermal recovery; 0=off)")
    ap.add_argument("--pipe-input", action="store_true",
                    help="feed fixtures via a real pipe (cat producer) instead of a regular file")
    ap.add_argument("--cells", default=None,
                    help="comma-separated benchmark_id filter (repeatability reruns)")
    ap.add_argument("--thp-expected", choices=["always", "madvise", "never"],
                    default=os.environ.get("G8_THP_EXPECTED") or None,
                    help="require this effective THP state (both enabled "
                         "and shmem_enabled) before running; refuse a "
                         "mislabeled tier if it does not match")
    args = ap.parse_args()
    manifest = json.load(open(args.manifest))
    SIZES.update(manifest["sizes"])
    # Fail-closed selection check BEFORE fixture generation (round-4
    # review fix): an explicit --cells resolving to zero cells must
    # die here in seconds, never fall through to an unfiltered run.
    cells = [c for c in manifest["cells"]
             if args.section == "all"
             or (args.section == "stage0") == (c["mode"] == "stage0")]
    if args.cells is not None:
        want = {w for w in args.cells.split(",") if w}
        cells = [c for c in cells if c["benchmark_id"] in want]
        if not cells:
            raise SystemExit(
                "FATAL: --cells selected no cells (empty or unmatched "
                "selection would run the whole section unfiltered); "
                "check the selector against the manifest")
    # --- preflight BEFORE fixture generation / any batch output ---
    thp = _rg.thp_state(args.thp_expected)
    if not thp["ok"]:
        raise SystemExit("FATAL: " + thp["message"])
    fd_pre = _runner_fd_preflight(cells)
    if not fd_pre["ok"]:
        raise SystemExit("FATAL: " + fd_pre["message"])
    _target_s = ((manifest.get("rental") or {})
                 .get("runtime_targeted") or {}).get("target_s")
    _mem_cells = list(cells)
    if any(c["mode"] == "stage0" for c in cells):
        # stage0 runs also materialize the legacy W1-medium fixture.
        _mem_cells.append({"mode": "dpl", "workload": "W1",
                           "size_class": "medium",
                           "input_bytes": SIZES.get("medium", 0)})
    fixture_chk = _rg.check_fixture_memory(_mem_cells, target_s=_target_s)
    if not fixture_chk["ok"]:
        raise SystemExit("FATAL: " + fixture_chk["message"])
    scratch_chk = _rg.check_scratch(args.outdir, cells)
    if not scratch_chk["ok"]:
        raise SystemExit("FATAL: " + scratch_chk.get("message", "scratch preflight failed"))
    # Non-tmpfs input placements materialize a second copy of the
    # selected fixtures in FIXDIRS[placement]; check that storage too.
    fixture_disk = {}
    for placement in sorted({c.get("input_placement", "tmpfs")
                             for c in cells}):
        if placement == "tmpfs":
            continue
        pdir = FIXDIRS[placement]
        pcells = [c for c in cells
                  if c.get("input_placement", "tmpfs") == placement]
        chk = _rg.check_fixture_disk(pdir, pcells)
        fixture_disk[placement] = chk
        if not chk["ok"]:
            raise SystemExit("FATAL: " + chk["message"])
    # ML corpora live in G8_MLBENCH_TMPDIR (or outdir/tmp/mlbench);
    # preflight that directory's storage before any corpus/bench work.
    _ml_cells = [c for c in cells if c["mode"] == "mlbench"]
    ml_corpus_preflight = None
    if _ml_cells:
        _mltmp_pre = (os.environ.get("G8_MLBENCH_TMPDIR")
                      or os.path.join(args.outdir, "tmp", "mlbench"))
        try:
            ml_corpus_preflight = _rg.check_ml_corpus_disk(
                _mltmp_pre, _ml_cells)
        except ValueError as e:
            raise SystemExit("FATAL: " + str(e))
        if not ml_corpus_preflight["ok"]:
            raise SystemExit("FATAL: "
                             + ml_corpus_preflight.get("message",
                                                       "ML corpus preflight failed"))
    env_cap = _rg.environment_capture()
    try:
        os.makedirs(args.outdir, exist_ok=True)
        tmp = os.path.join(args.outdir, "tmp")
        drivers = os.path.join(args.outdir, "drivers")
        for d in (tmp, drivers):
            os.makedirs(d, exist_ok=True)
    except OSError as e:
        raise SystemExit(_rg.io_error_diagnostic(args.outdir, e))
    # fixtures + expected hashes (ONLY selected cells' fixtures: avoids
    # silently generating/holding an unselected manifest's whole live set)
    fixtures, hashes, expected = {}, {}, {}
    combos = sorted({(c["workload"], c["size_class"]) for c in cells})
    for w, sz in combos:
        try:
            fixtures[(w, sz)] = fixture_path(w, sz)
        except OSError as e:
            raise SystemExit(_rg.io_error_diagnostic(
                f"fixture {w}-{sz} in {FIXDIR}", e))
        fixtures[(w, sz, "tmpfs")] = fixtures[(w, sz)]
        ih, uh = fixture_hashes(w, sz)
        hashes[(w, sz)] = (ih, uh)
        expected[(w, sz, "bash")] = ih
        expected[(w, sz, "python-locked")] = uh if w == "W1" else ih
        expected[(w, sz, "python-stream")] = uh if w == "W1" else ih
        print(f"fixture {w}-{sz} {HASH_ALG}={ih[:16]}…", flush=True)
    # Input-placement fixtures: identical bytes, different directory.
    # Content identity vs the tmpfs fixture is asserted (ML fixtures
    # are file-hashed; W-pattern fixtures are analytic).
    _placements = sorted({c.get("input_placement", "tmpfs")
                           for c in cells})
    for placement in _placements:
        if placement == "tmpfs":
            continue
        fixdir = FIXDIRS[placement]
        _pcombos = sorted({
            (c["workload"], c["size_class"]) for c in cells
            if c.get("input_placement", "tmpfs") == placement})
        for w, sz in _pcombos:
            try:
                p = fixture_path(w, sz, fixdir)
            except OSError as e:
                raise SystemExit(_rg.io_error_diagnostic(
                    f"fixture[{placement}] {w}-{sz} in {fixdir}", e))
            fixtures[(w, sz, placement)] = p
            if w.startswith("ML-"):
                assert hash_file_cached(p) == hashes[(w, sz)][0], \
                    f"block fixture {w}-{sz} content drift vs tmpfs"
            print(f"fixture[{placement}] {w}-{sz} -> {p}", flush=True)
    # stage0 fixture: W1 medium bytes (only when a stage0 cell is run)
    if any(c["mode"] == "stage0" for c in cells):
        fixtures[("W1", "medium")] = fixture_path("W1", "medium")
        hashes[("W1", "medium")] = fixture_hashes("W1", "medium")
    env_snap = env_snapshot()
    _mltmp = os.environ.get("G8_MLBENCH_TMPDIR")
    if _mltmp:
        env_snap["mlbench_tmpdir"] = {
            **_rg.disk_stats(_mltmp),
            "quota": _rg.quota_best_effort(_mltmp),
        }
    env_snap.update({
        "thp_effective": thp["thp_effective"],
        "thp_shmem_effective": thp["thp_shmem_effective"],
        "thp_expected": thp["thp_expected"],
        "thp_match": thp["thp_match"],
        "thp_writable": thp["thp_writable"],
        "thp_enabled_writable": thp.get("thp_enabled_writable"),
        "thp_shmem_writable": thp.get("thp_shmem_writable"),
        "fixture_budget": fixture_chk,
        "fixture_disk_preflight": fixture_disk,
        "ml_corpus_preflight": ml_corpus_preflight,
        "scratch_preflight": scratch_chk,
        "fd_preflight": fd_pre,
        "mempolicy_probe": env_cap["set_mempolicy_probe"],
        "cpus_allowed_list": env_cap["cpus_allowed_list"],
        "mems_allowed_list": env_cap["mems_allowed_list"],
        "rlimit_nofile": env_cap["rlimit_nofile"],
        "memory_available": env_cap["memory"],
        "environment": env_cap,
    })
    env_path = os.path.join(args.outdir, "env.json")
    try:
        with open(env_path, "w") as f:
            json.dump(env_snap, f, indent=1)
    except OSError as e:
        raise SystemExit(_rg.io_error_diagnostic(env_path, e))
    artifact_hash = hash_file(FRUN)[:16]
    ctx = {"tmp": tmp, "drivers": drivers, "fixtures": fixtures,
           "pipe_input": args.pipe_input,
           "hashes": hashes, "expected": expected,
           "source_commit": manifest["source_commit"],
           "stage0_commit": manifest["stage0_source_commit"],
           "artifact_hash": artifact_hash}
    ctx["plugins"] = build_plugins(cells, args.outdir)
    if any(c.get("pin_only") for c in cells):
        global EPERM_SHIM
        EPERM_SHIM = build_eperm_shim(args.outdir)
    random.Random(args.seed).shuffle(cells)
    runs_path = os.path.join(args.outdir, "runs.jsonl")
    summary = _load_runs_summary(runs_path) if os.path.exists(runs_path) else {}
    done = {(r["benchmark_id"], r["warmup_or_measured"], r["repetition"])
            for rs in summary.values() for r in rs}
    with open(runs_path, "a") as jf:
        for cell in cells:
            for kind, n in (("warmup", cell["warmup"]),
                            ("measured", cell["reps"])):
                for rep in range(1, n + 1):
                    if (cell["benchmark_id"], kind, rep) in done:
                        continue
                    if args.cooldown_s > 0:
                        # Thermal/frequency recovery between runs: sustained
                        # back-to-back cells measurably decay clocks on this
                        # chassis (same invocation 1210MB/s idle vs ~740MB/s
                        # mid-tier, G8 spike 4). Sleep is untimed.
                        time.sleep(args.cooldown_s)
                    try:
                        rec = run_one(cell, kind, rep, ctx)
                    except subprocess.TimeoutExpired:
                        rec = {"benchmark_id": cell["benchmark_id"],
                               "warmup_or_measured": kind, "repetition": rep,
                               "exit_status": "timeout",
                               "integrity_status": False, "elapsed_ns": None,
                               "bytes_per_second": None}
                    try:
                        jf.write(json.dumps(rec) + "\n")
                        jf.flush()
                    except OSError as e:
                        raise SystemExit(_rg.io_error_diagnostic(
                            runs_path, e))
                    summary.setdefault(cell["benchmark_id"], []).append(rec)
                    print(f"{cell['benchmark_id']} {kind}#{rep} "
                          f"rc={rec.get('exit_status')} "
                          f"Bps={rec.get('bytes_per_second')} "
                          f"ok={rec.get('integrity_status')}", flush=True)
    out_summary = {}
    for cid, rs in summary.items():
        meas = [r for r in rs if r.get("warmup_or_measured") == "measured"
                and r.get("integrity_status")]
        out_summary[cid] = {
            "measured_valid": len(meas),
            "measured_total": sum(1 for r in rs
                                   if r.get("warmup_or_measured") == "measured"),
            "stats": stats(meas),
        }
    try:
        with open(os.path.join(args.outdir, "summary.json"), "w") as f:
            json.dump(out_summary, f, indent=1)
    except OSError as e:
        raise SystemExit(_rg.io_error_diagnostic(
            os.path.join(args.outdir, "summary.json"), e))
    print(f"SUMMARY cells={len(out_summary)} -> {args.outdir}/summary.json")


if __name__ == "__main__":
    main()
