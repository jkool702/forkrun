#!/usr/bin/env python3
"""Shared resource/environment preflight helpers for the G8 runner.

Single implementation of the fixture live-set memory budget, scratch
space/inode/quota preflight, THP effective-vs-expected attestation,
allowed CPU/memory-node capture, and best-effort set_mempolicy probe.
Used by gen_manifest.py and run_g8_benchmarks.py; import as a plain
module from the G8 directory (no third-party dependencies).
"""
from __future__ import annotations

import ctypes
import errno
import json
import os
import re
import shutil
import subprocess
import sys

FIXTURE_MEM_FRACTION = 0.40


def parse_meminfo():
    out = {}
    try:
        with open("/proc/meminfo") as fh:
            for line in fh:
                if ":" not in line:
                    continue
                k, v = line.split(":", 1)
                parts = v.split()
                if parts and parts[0].isdigit():
                    out[k] = int(parts[0]) * 1024
    except OSError:
        pass
    return out


def _cgroup_candidates(proc_cgroup_text=None, mounts_text=None,
                       mount_root=None):
    """(max_path, current_path) candidates for the process's v2 and v1
    memory cgroup HIERARCHY: the process's own cgroup, every enabled
    ancestor up to the mount root, and the relevant controller mount.
    The tightest applicable ancestor is evaluated by cgroup_memory()."""
    if proc_cgroup_text is None:
        try:
            proc_cgroup_text = open("/proc/self/cgroup").read()
        except OSError:
            proc_cgroup_text = ""
    if mounts_text is None:
        try:
            mounts_text = open("/proc/mounts").read()
        except OSError:
            mounts_text = ""
    mounts = []
    for line in mounts_text.splitlines():
        p = line.split()
        if len(p) >= 4:
            mounts.append((_unescape_mount(p[1]), p[2], p[3].split(",")))

    v2_mounts = [m for m, fstype, _opts in mounts if fstype == "cgroup2"]
    if mount_root is not None:
        v2_mounts = [os.path.abspath(mount_root)]
    elif not v2_mounts:
        v2_mounts = ["/sys/fs/cgroup"]

    v2_rels = []
    v1_rels = []
    for line in proc_cgroup_text.splitlines():
        p = line.split(":", 2)
        if len(p) != 3:
            continue
        hier, ctrls, rel = p
        if hier == "0":
            v2_rels.append(rel)
        if "memory" in ctrls.split(","):
            v1_rels.append(rel)
    if not v2_rels:
        v2_rels = [""]

    cands = []
    seen = set()

    def _add(maxp, curp):
        key = (maxp, curp)
        if key not in seen:
            seen.add(key)
            cands.append(key)

    def _walk(mnt, rel, maxname, curname):
        mnt = os.path.abspath(mnt)
        parts = [x for x in (rel or "").strip("/").split("/") if x]
        d = os.path.join(mnt, *parts) if parts else mnt
        while True:
            _add(os.path.join(d, maxname), os.path.join(d, curname))
            if os.path.abspath(d) == mnt:
                break
            parent = os.path.dirname(os.path.abspath(d))
            if parent == os.path.abspath(d):
                break
            d = parent

    for mnt in v2_mounts:
        for rel in v2_rels:
            _walk(mnt, rel, "memory.max", "memory.current")

    v1_mounts = [m for m, fstype, opts in mounts
                 if fstype == "cgroup"
                 and ("memory" in opts or m.endswith("/memory"))]
    if mount_root is None and not v1_mounts:
        v1_mounts = ["/sys/fs/cgroup/memory"]
    if v1_mounts:
        if not v1_rels:
            v1_rels = [""]
        for mnt in v1_mounts:
            for rel in v1_rels:
                _walk(mnt, rel, "memory.limit_in_bytes",
                      "memory.usage_in_bytes")
    return cands


def cgroup_memory_all(candidates=None):
    """All finite memory cgroup constraints on the current hierarchy."""
    out = []
    for maxp, curp in (candidates if candidates is not None
                       else _cgroup_candidates()):
        try:
            raw = open(maxp).read().strip()
            cur = int(open(curp).read().strip())
            if raw in ("max", ""):
                continue
            lim = int(raw)
            if lim >= (1 << 60):  # v1 "unlimited" sentinel
                continue
            out.append({"path": maxp, "limit_bytes": lim,
                        "current_bytes": cur,
                        "available_bytes": max(0, lim - cur)})
        except (OSError, ValueError):
            continue
    return out


def _tightest_cgroup(constraints):
    if not constraints:
        return None
    return min(constraints, key=lambda c: c["available_bytes"])


def cgroup_memory(candidates=None):
    """Return (limit_bytes|None, current_bytes|None, path) for the
    tightest (smallest remaining) finite constraint along the cgroup
    ancestor chain; None when no finite limit applies."""
    best = _tightest_cgroup(cgroup_memory_all(candidates))
    if best is None:
        return None, None, None
    return best["limit_bytes"], best["current_bytes"], best["path"]


def available_memory_bytes():
    mi = parse_meminfo()
    total = mi.get("MemTotal")
    avail = mi.get("MemAvailable")
    if avail is None:
        free = mi.get("MemFree", 0)
        buffers = mi.get("Buffers", 0)
        cached = mi.get("Cached", 0)
        avail = free + buffers + cached
    cg_all = cgroup_memory_all()
    best = _tightest_cgroup(cg_all)
    cg_lim = best["limit_bytes"] if best else None
    cg_cur = best["current_bytes"] if best else None
    cg_path = best["path"] if best else None
    eff = avail
    source = "proc_meminfo_MemAvailable"
    if best is not None:
        cg_avail = best["available_bytes"]
        if cg_avail < eff:
            eff = cg_avail
            source = f"cgroup({cg_path})"
    return {
        "mem_total_bytes": total,
        "mem_available_bytes": avail,
        "cgroup_limit_bytes": cg_lim,
        "cgroup_current_bytes": cg_cur,
        "cgroup_constraints": cg_all,
        "available_bytes": eff,
        "available_source": source,
        "mem_total_gib": round(total / 2**30, 2) if total else None,
        "available_gib": round(eff / 2**30, 2),
    }


def fixture_live_bytes(cells):
    """Estimated live set of distinct runner fixtures (tmpfs bytes).

    Unique (workload, size_class) among non-mlbench cells (stage0
    reads its own W1-large fixture through the runner too); historical
    mlbench corpora live in G8_MLBENCH_TMPDIR and are tracked separately.
    """
    live = {}
    for c in cells:
        if c.get("mode") == "mlbench":
            continue
        b = int(c.get("input_bytes") or 0)
        if b <= 0:
            continue
        k = (c.get("workload"), c.get("size_class"))
        live[k] = max(live.get(k, 0), b)
    return sum(live.values()), {
        f"{w}-{s}": b for (w, s), b in sorted(live.items())}


def check_fixture_memory(cells, limit_fraction=FIXTURE_MEM_FRACTION,
                         target_s=None):
    mem = available_memory_bytes()
    live, detail = fixture_live_bytes(cells)
    limit = int(mem["available_bytes"] * limit_fraction)
    ok = live <= limit
    res = {
        "ok": ok, "live_bytes": live, "live_gib": round(live / 2**30, 2),
        "available_bytes": mem["available_bytes"],
        "available_gib": mem["available_gib"],
        "available_source": mem["available_source"],
        "limit_fraction": limit_fraction,
        "limit_bytes": limit, "limit_gib": round(limit / 2**30, 2),
        "fixtures": detail,
    }
    if not ok:
        msg = (
            f"fixture live set {res['live_gib']} GiB exceeds "
            f"{int(limit_fraction * 100)}% of available memory "
            f"({res['available_gib']} GiB available, limit "
            f"{res['limit_gib']} GiB; source={mem['available_source']}). "
            "Refusing to generate/use this fixture set.")
        if target_s and live > 0 and limit > 0:
            sugg = max(0.1, round(target_s * (limit * 0.9 / live), 2))
            res["suggested_target_s"] = sugg
            msg += (f" Reduce sizing before generation, e.g. regenerate "
                    f"with --target-s {sugg} (or lower --rate-scale); "
                    "the manifest size/rate will not be changed silently.")
        res["message"] = msg
    return res


def _unescape_mount(s):
    return re.sub(r"\\040", " ", s)


def backing_fs(path):
    ap = os.path.abspath(path)
    try:
        with open("/proc/mounts") as fh:
            lines = fh.readlines()
    except OSError:
        return {"mount": None, "fstype": None, "options": [], "source": None}
    best = None
    for line in lines:
        p = line.split()
        if len(p) < 4:
            continue
        src, mnt, fs, opts = _unescape_mount(p[0]), _unescape_mount(p[1]), p[2], p[3]
        if ap == mnt or ap.startswith(mnt.rstrip("/") + "/") or mnt == "/":
            if best is None or len(mnt) > len(best[1]):
                best = (src, mnt, fs, opts)
    if best is None:
        return {"mount": None, "fstype": None, "options": [], "source": None}
    return {"source": best[0], "mount": best[1], "fstype": best[2],
            "options": best[3].split(",")}


def _existing_ancestor(path):
    p = os.path.abspath(path)
    while not os.path.exists(p):
        nxt = os.path.dirname(p)
        if nxt == p:
            break
        p = nxt
    return p


def disk_stats(path):
    probe = _existing_ancestor(path)
    fs = backing_fs(probe)
    try:
        st = os.statvfs(probe)
    except OSError as e:
        return {
            "path": os.path.abspath(path), "probe_path": probe,
            "backing_fs": fs, "free_bytes": 0, "total_bytes": 0,
            "free_gib": 0.0, "total_gib": 0.0, "free_inodes": 0,
            "total_inodes": None, "error": str(e),
        }
    frsize = st.f_frsize or st.f_bsize
    free_bytes = st.f_bavail * frsize
    total_bytes = st.f_blocks * frsize
    free_inodes = st.f_favail if st.f_files else None
    total_inodes = st.f_files or None
    return {
        "path": os.path.abspath(path),
        "probe_path": probe,
        "backing_fs": fs,
        "free_bytes": free_bytes,
        "total_bytes": total_bytes,
        "free_gib": round(free_bytes / 2**30, 2),
        "total_gib": round(total_bytes / 2**30, 2),
        "free_inodes": free_inodes,
        "total_inodes": total_inodes,
    }


def quota_best_effort(path):
    """Best-effort user quota report.  Linux has no portable quota API;
    report honestly when undiscoverable and let write errors surface."""
    fs = backing_fs(path)
    tool = shutil.which("quota")
    out = {
        "discoverable": False,
        "tool": tool,
        "mount": fs.get("mount"),
        "fstype": fs.get("fstype"),
        "mount_quota_options": [o for o in fs.get("options", [])
                                if "quota" in o],
        "raw": None,
        "reason": None,
    }
    if not tool:
        out["reason"] = "quota(1) not installed; df/statvfs cannot see quota"
        return out
    try:
        p = subprocess.run([tool, "-w", "-s"], capture_output=True,
                           text=True, timeout=5)
        if p.returncode == 0 and p.stdout.strip():
            out["raw"] = p.stdout.strip()
            out["discoverable"] = True
        else:
            out["reason"] = (p.stderr.strip() or
                             f"quota rc={p.returncode} no output")
    except (OSError, subprocess.TimeoutExpired) as e:
        out["reason"] = str(e)
    return out


def _space_report(path, required, req_inodes, what, shown_path):
    stats = disk_stats(path)
    quota = quota_best_effort(path)
    ok_bytes = stats["free_bytes"] >= required
    ok_inodes = (stats["free_inodes"] is None
                 or stats["free_inodes"] >= req_inodes)
    res = {
        "ok": ok_bytes and ok_inodes,
        "path_kind": what,
        "required_bytes": required,
        "required_gib": round(required / 2**30, 2),
        "required_inodes": req_inodes,
        "quota": quota,
        # quota(1) availability is filesystem/format dependent; its
        # output is recorded for operator visibility only and is NOT
        # part of the hard ok decision.  Hard gate on statvfs bytes/
        # inodes here; actual write EDQUOT aborts loudly via the IO
        # error path instead of being silently accepted.
        "quota_enforced": False,
        "quota_policy": "advisory_best_effort_only",
        "quota_note": ("quota(1) output is advisory metadata, not a "
                       "hard preflight limit; actual write EDQUOT aborts "
                       "the batch with path/resource diagnostic"),
        **stats,
    }
    if shown_path is not None:
        res[what + "_path"] = shown_path
    if not res["ok"]:
        bits = []
        if not ok_bytes:
            bits.append(
                f"free bytes {stats['free_bytes']} ({stats['free_gib']} GiB) "
                f"< required {required} ({res['required_gib']} GiB)")
        if not ok_inodes:
            bits.append(
                f"free inodes {stats['free_inodes']} < required {req_inodes}")
        if stats.get("error"):
            bits.append(f"statvfs error: {stats['error']}")
        res["message"] = (
            f"{what} budget insufficient for {shown_path or path} "
            f"(backing fs={stats['backing_fs']}: {bits}); free space via "
            "df is not proof of usable quota — clear space or reduce the "
            "selected cells before this batch starts.")
    return res


def check_scratch(outdir, cells, margin_fraction=0.25,
                  min_overhead=256 * 2**20):
    """Preflight scratch budget for one runner outdir.

    Scratch holds one cell output at a time (out.bin overwritten),
    drivers, reports, and logs; estimate is max input/output size plus
    max(256 MiB, 25%) safety.  Refuses before cells run if free space
    or inodes are insufficient; quota visibility is reported as
    advisory metadata (quota_enforced=false), not a hard gate.
    """
    max_out = 0
    for c in cells:
        if c.get("mode") == "stage0":
            continue
        max_out = max(max_out, int(c.get("input_bytes") or 0))
    overhead = max(int(min_overhead), int(max_out * margin_fraction))
    required = max_out + overhead
    req_inodes = max(1024, len(cells) * 8 + 256)
    res = _space_report(outdir, required, req_inodes, "scratch",
                        os.path.abspath(os.path.join(outdir, "tmp")))
    res["estimated_output_bytes"] = max_out
    res["cells"] = len(cells)
    return res


def check_fixture_disk(fixdir, cells, margin_fraction=0.10,
                       min_overhead=128 * 2**20):
    """Preflight storage for non-tmpfs fixture dirs (block placement).

    Required bytes = distinct fixture live set for these cells + max(128
    MiB, 10%) safety; inode requirement covers one file per distinct
    fixture plus hash sidecars/temp blocks.  Reuses the same free-space
    / inode hard decision as scratch; quota remains advisory metadata.
    """
    live, detail = fixture_live_bytes(cells)
    required = live + max(int(min_overhead), int(live * margin_fraction))
    req_inodes = max(64, len(detail) * 4 + 32)
    res = _space_report(fixdir, required, req_inodes, "fixture",
                        os.path.abspath(fixdir))
    res["estimated_fixture_bytes"] = live
    res["fixtures"] = detail
    return res


ML_BENCH_RECORDS = 5_000_000
ML_DEFAULT_VARIANTS = ("light", "medium", "heavy")
# Conservative bytes/record incl. JSON overhead, rounded up from the
# deterministic generator at 5M records (measured light/medium/heavy
# ~105.9 / 469.7 / 1391.6 B/record on 2026-12-29).
ML_VARIANT_BYTES_PER_RECORD = {
    "light": 110,
    "medium": 480,
    "heavy": 1400,
}


def ml_corpus_variants(cells):
    """Requested ML corpus variants (shared dir union) for selected cells."""
    if not any(c.get("mode") == "mlbench" for c in cells):
        return []
    seen = set()
    for c in cells:
        if c.get("mode") != "mlbench":
            continue
        raw = c.get("ml_variants")
        parts = ([x.strip() for x in raw.split(",") if x.strip()]
                 if raw else list(ML_DEFAULT_VARIANTS))
        for v in parts:
            if v not in ML_VARIANT_BYTES_PER_RECORD:
                raise ValueError(f"unknown ML corpus variant {v!r}")
            seen.add(v)
    return [v for v in ML_DEFAULT_VARIANTS if v in seen]


def check_ml_corpus_storage(tmpdir, variants, records=ML_BENCH_RECORDS,
                            margin_fraction=0.10,
                            min_overhead=128 * 2**20):
    """Disk/inode preflight for ML corpora in a given directory.

    Estimates each requested variant at `records`; existing file bytes
    count toward the budget (a partial file is unlinked and regenerated,
    so only the remaining bytes are required). Refuses before corpus or
    batch work if the directory cannot hold the corpus plus overhead.
    """
    variants = list(variants)
    for v in variants:
        if v not in ML_VARIANT_BYTES_PER_RECORD:
            raise ValueError(f"unknown ML corpus variant {v!r}")
    if not variants:
        return {"ok": True, "variants": [], "required_bytes": 0,
                "no_mlbench_cells": True}
    est = {v: ML_VARIANT_BYTES_PER_RECORD[v] * int(records)
           for v in variants}
    existing = {}
    additional = 0
    for v, want in est.items():
        path = os.path.join(tmpdir, f"ml_{v}.jsonl")
        try:
            have = os.path.getsize(path)
        except OSError:
            have = 0
        existing[v] = have
        additional += max(0, want - have)
    overhead = max(int(min_overhead), int(additional * margin_fraction))
    required = additional + overhead
    req_inodes = max(64, len(variants) * 4 + 32)
    res = _space_report(tmpdir, required, req_inodes, "ml_corpus",
                        os.path.abspath(tmpdir))
    res["variants"] = variants
    res["records"] = int(records)
    res["estimated_bytes"] = est
    res["existing_bytes"] = existing
    res["additional_bytes"] = additional
    return res


def check_ml_corpus_disk(tmpdir, cells, margin_fraction=0.10,
                         min_overhead=128 * 2**20):
    """Corpus-dir storage preflight for the mlbench cells in `cells`."""
    variants = ml_corpus_variants(cells)
    if not variants:
        return {"ok": True, "variants": [], "required_bytes": 0,
                "no_mlbench_cells": True}
    return check_ml_corpus_storage(tmpdir, variants, ML_BENCH_RECORDS,
                                   margin_fraction, min_overhead)

_THP_PATH = "/sys/kernel/mm/transparent_hugepage/enabled"
_THP_SHMEM_PATH = "/sys/kernel/mm/transparent_hugepage/shmem_enabled"


def _read_raw(p):
    try:
        return open(p).read().strip()
    except OSError:
        return None


def _parse_thp(raw):
    if not raw:
        return "unavailable"
    m = re.search(r"\[([^\]]+)\]", raw)
    return m.group(1) if m else "unknown"


def thp_state(expected=None):
    raw_en = _read_raw(_THP_PATH)
    raw_sh = _read_raw(_THP_SHMEM_PATH)
    eff_en = _parse_thp(raw_en)
    eff_sh = _parse_thp(raw_sh)
    writable_en = bool(_THP_PATH and os.access(_THP_PATH, os.W_OK))
    writable_sh = bool(_THP_SHMEM_PATH
                       and os.access(_THP_SHMEM_PATH, os.W_OK))
    writable = writable_en and writable_sh
    res = {
        "thp_enabled_raw": raw_en,
        "thp_shmem_enabled_raw": raw_sh,
        "thp_effective": eff_en,
        "thp_shmem_effective": eff_sh,
        "thp_expected": expected,
        "thp_enabled_writable": writable_en,
        "thp_shmem_writable": writable_sh,
        "thp_writable": writable,
        "thp_match": None,
        "ok": True,
    }
    if expected:
        match = (eff_en == expected and eff_sh == expected)
        res["thp_match"] = match
        res["ok"] = match
        if not match:
            res["message"] = (
                f"THP effective state is enabled=[{eff_en}] "
                f"shmem=[{eff_sh}], but tier expects [{expected}]. "
                f"sysfs writable={writable}. Apply the requested setting "
                "(requires privilege; see runbook) before scoring this "
                "tier, or run the primary tier; refusing to mislabel it.")
    return res


def status_list(field):
    try:
        with open("/proc/self/status") as fh:
            for line in fh:
                if line.startswith(field + ":"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return None


def fd_limits():
    try:
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        return {"soft": None if soft == resource.RLIM_INFINITY else soft,
                "hard": None if hard == resource.RLIM_INFINITY else hard}
    except Exception:
        return {"soft": None, "hard": None}


def parse_node_list(spec):
    """Parse a Linux list like '0-3,8,10-12' into a set of ints."""
    nodes = set()
    if not spec:
        return nodes
    for part in spec.replace("\n", "").split(","):
        part = part.strip()
        if not part:
            continue
        try:
            if "-" in part:
                a, b = part.split("-", 1)
                lo, hi = int(a), int(b)
                if lo <= hi:
                    nodes.update(range(lo, hi + 1))
            else:
                nodes.add(int(part))
        except ValueError:
            continue
    return nodes


def build_nodemask_words(node_ids, word_bits=None):
    """Build a correctly sized nodemask for set_mempolicy(2).

    Returns (words, maxnode): `words` is a Python int list of exactly
    ceil(maxnode / bits_per_word) unsigned-long words, and maxnode is
    highest_node+1.  Kernel rounds maxnode up to a word multiple; the
    allocation therefore covers every bit the kernel may read.
    """
    ids = sorted({int(n) for n in node_ids})
    if not ids or ids[0] < 0:
        raise ValueError("node_ids must be a non-empty list of >=0 ints")
    if word_bits is None:
        word_bits = ctypes.sizeof(ctypes.c_ulong) * 8
    # Linux's get_nodes() decrements maxnode before masking; node N
    # therefore needs maxnode >= N+2 to be included.  Round that up to
    # a whole number of unsigned-long words so the allocated array is
    # exactly the width the kernel may inspect.
    need = max(ids) + 2
    nwords = (need + word_bits - 1) // word_bits
    maxnode = nwords * word_bits
    words = [0] * nwords
    for n in ids:
        words[n // word_bits] |= 1 << (n % word_bits)
    return words, maxnode


def select_mempolicy_probe_node(online, allowed, has_memory):
    """Pick a node that is online, memory-bearing, and allowed.

    `None`/missing allowed set is treated as unrestricted (suitable for
    hosts without a readable Mems_allowed_list); an explicitly empty
    set has no candidate.  Deterministic smallest node id.
    """
    online = set(online)
    has_memory = set(has_memory)
    if allowed is None:
        candidates = online & has_memory
    else:
        candidates = online & set(allowed) & has_memory
    return min(candidates) if candidates else None


def _node_has_memory(sysfs_root="/sys"):
    base = os.path.join(sysfs_root, "devices/system/node")
    raw = _read_raw(os.path.join(base, "has_memory"))
    if raw is not None:
        nodes = parse_node_list(raw)
        if nodes:
            return nodes
    # Older kernels lack has_memory (or it is empty): inspect per-node
    # meminfo MemTotal.
    out = set()
    try:
        names = os.listdir(base)
    except OSError:
        return out
    for name in names:
        if not name.startswith("node") or not name[4:].isdigit():
            continue
        meminfo = _read_raw(os.path.join(base, name, "meminfo")) or ""
        for line in meminfo.splitlines():
            if "MemTotal:" in line:
                parts = line.split("MemTotal:", 1)[1].split()
                try:
                    if int(parts[0]) > 0:
                        out.add(int(name[4:]))
                except (IndexError, ValueError):
                    pass
                break
    return out


def _probe_fields(sysfs_root="/sys", allowed_nodes=None):
    online_spec = _read_raw(os.path.join(
        sysfs_root, "devices/system/node/online")) or ""
    online = parse_node_list(online_spec)
    has_memory = _node_has_memory(sysfs_root)
    if allowed_nodes is None:
        allowed_spec = status_list("Mems_allowed_list")
        allowed = (parse_node_list(allowed_spec)
                   if allowed_spec is not None else None)
    else:
        allowed = set(allowed_nodes)
    return online, allowed, has_memory


def probe_set_mempolicy(sysfs_root="/sys", allowed_nodes=None):
    """Run set_mempolicy(MPOL_BIND, valid allowed node) in a throwaway child.

    Selects a node from (online & memory-bearing & Mems_allowed); builds
    a correctly sized nodemask (supporting node IDs >= 64 / multiple
    unsigned-long words) and passes its real width as maxnode.  Returns
    {"status": "ok"|"eperm"|"error"|"unsupported"|"no_allowed_node", ...}.
    Does not touch the caller's policy.
    """
    online, allowed, has_memory = _probe_fields(sysfs_root, allowed_nodes)
    node = select_mempolicy_probe_node(online, allowed, has_memory)
    if node is None:
        return {
            "status": "no_allowed_node",
            "online": sorted(online),
            "allowed": sorted(allowed) if allowed is not None else None,
            "has_memory": sorted(has_memory),
            "error": "no node in online & memory-bearing & allowed set",
        }
    words, maxnode = build_nodemask_words([node])
    code = r"""
import ctypes, json, os, sys
m = os.uname().machine
nr = {'x86_64': 238, 'aarch64': 237, 'riscv64': 237}.get(m)
node = int(sys.argv[1]); maxnode = int(sys.argv[2])
words = json.loads(sys.argv[3])
if nr is None:
    print(json.dumps({'status':'unsupported','arch':m})); raise SystemExit(0)
try:
    libc = ctypes.CDLL(None, use_errno=True)
    arr = (ctypes.c_ulong * len(words))(*words)
    rc = libc.syscall(ctypes.c_long(nr), ctypes.c_int(2),
                      ctypes.c_void_p(ctypes.addressof(arr)),
                      ctypes.c_ulong(maxnode))
    e = ctypes.get_errno()
    if rc == 0:
        # Reset policy in this throwaway child (also validates default).
        libc.syscall(ctypes.c_long(nr), ctypes.c_int(0),
                     ctypes.c_void_p(0), ctypes.c_ulong(0))
        print(json.dumps({'status':'ok','node':node,'maxnode':maxnode,
                          'nodemask_words':len(words)}))
    else:
        name = os.strerror(e)
        st = 'eperm' if e == 1 else 'error'
        print(json.dumps({'status':st,'errno':e,'error':name,
                          'node':node,'maxnode':maxnode,
                          'nodemask_words':len(words)}))
except Exception as exc:
    print(json.dumps({'status':'error','error':str(exc)}))
"""
    try:
        p = subprocess.run([sys.executable, "-c", code, str(node),
                            str(maxnode), json.dumps(words)],
                           capture_output=True, text=True, timeout=10)
        for line in reversed(p.stdout.strip().splitlines()):
            try:
                return json.loads(line)
            except ValueError:
                continue
        return {"status": "error",
                "error": (p.stderr or "")[-200:],
                "node": node, "maxnode": maxnode}
    except (OSError, subprocess.TimeoutExpired) as e:
        return {"status": "error", "error": str(e),
                "node": node, "maxnode": maxnode}

def environment_capture():
    mem = available_memory_bytes()
    return {
        "memory": mem,
        "thp": thp_state(),
        "numa_balancing_raw": _read_raw("/proc/sys/kernel/numa_balancing"),
        "numa_balancing_enabled": (_read_raw("/proc/sys/kernel/numa_balancing")
                                   == "1"),
        "cpus_allowed_list": status_list("Cpus_allowed_list"),
        "mems_allowed_list": status_list("Mems_allowed_list"),
        "rlimit_nofile": fd_limits(),
        "set_mempolicy_probe": probe_set_mempolicy(),
        "cpu_count": os.cpu_count(),
        "node_online": _read_raw("/sys/devices/system/node/online"),
    }


def io_error_diagnostic(where, err):
    """Explicit EDQUOT/ENOSPC/EMFILE classification for write failures."""
    eno = getattr(err, "errno", None)
    kind = {errno.EDQUOT: "disk quota exceeded",
            errno.ENOSPC: "filesystem free space exhausted",
            errno.EMFILE: "process file-descriptor limit exhausted",
            errno.ENFILE: "system file table exhausted"}.get(eno, "I/O error")
    return (f"FATAL: {where}: {kind} (errno={eno}: "
            f"{os.strerror(eno) if eno else str(err)}); "
            "resource exhaustion detected — batch/evidence write failed")
