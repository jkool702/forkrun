#!/usr/bin/env python3
"""Shared resource/environment preflight helpers for the G8 runner.

Single implementation of the fixture live-set memory budget, scratch
space/inode/quota preflight, THP effective-vs-expected attestation,
allowed CPU/memory-node capture, and best-effort set_mempolicy probe.
Used by gen_manifest.py and run_g8_benchmarks.py; import as a plain
module from the G8 directory (no third-party dependencies).
"""
from __future__ import annotations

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


def _cgroup_candidates():
    """(memory.max, memory.current) candidate paths: cgroup-namespace
    root, this process's v2 cgroup path under the host mount, then v1."""
    cands = [("/sys/fs/cgroup/memory.max",
              "/sys/fs/cgroup/memory.current")]
    try:
        for line in open("/proc/self/cgroup"):
            if line.startswith("0::"):
                rel = line.split("::", 1)[1].strip().strip("/")
                if rel:
                    root = "/sys/fs/cgroup/" + rel
                    cands.append((root + "/memory.max",
                                  root + "/memory.current"))
                break
    except OSError:
        pass
    # v1 at namespace root and per-process controller path
    cands.append(("/sys/fs/cgroup/memory/memory.limit_in_bytes",
                  "/sys/fs/cgroup/memory/memory.usage_in_bytes"))
    return cands


def cgroup_memory():
    """Return (limit_bytes|None, current_bytes|None, path). V2 then V1."""
    for maxp, curp in _cgroup_candidates():
        try:
            raw = open(maxp).read().strip()
            cur = int(open(curp).read().strip())
            if raw in ("max", ""):
                continue
            lim = int(raw)
            if lim >= (1 << 60):  # v1 "unlimited" sentinel
                continue
            return lim, cur, maxp
        except (OSError, ValueError):
            continue
    return None, None, None


def available_memory_bytes():
    mi = parse_meminfo()
    total = mi.get("MemTotal")
    avail = mi.get("MemAvailable")
    if avail is None:
        free = mi.get("MemFree", 0)
        buffers = mi.get("Buffers", 0)
        cached = mi.get("Cached", 0)
        avail = free + buffers + cached
    cg_lim, cg_cur, cg_path = cgroup_memory()
    eff = avail
    source = "proc_meminfo_MemAvailable"
    if cg_lim is not None and cg_cur is not None:
        cg_avail = max(0, cg_lim - cg_cur)
        if cg_avail < eff:
            eff = cg_avail
            source = f"cgroup({cg_path})"
    return {
        "mem_total_bytes": total,
        "mem_available_bytes": avail,
        "cgroup_limit_bytes": cg_lim,
        "cgroup_current_bytes": cg_cur,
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
    or inodes are insufficient; quota visibility is reported.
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
    / inode / quota decision as scratch.
    """
    live, detail = fixture_live_bytes(cells)
    required = live + max(int(min_overhead), int(live * margin_fraction))
    req_inodes = max(64, len(detail) * 4 + 32)
    res = _space_report(fixdir, required, req_inodes, "fixture",
                        os.path.abspath(fixdir))
    res["estimated_fixture_bytes"] = live
    res["fixtures"] = detail
    return res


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
    writable = bool(_THP_PATH and os.access(_THP_PATH, os.W_OK))
    res = {
        "thp_enabled_raw": raw_en,
        "thp_shmem_enabled_raw": raw_sh,
        "thp_effective": eff_en,
        "thp_shmem_effective": eff_sh,
        "thp_expected": expected,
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


def probe_set_mempolicy():
    """Run set_mempolicy(MPOL_BIND, node-available) in a throwaway child.

    Returns {"status": "ok"|"eperm"|"error"|"unsupported", "errno":...}.
    Does not touch the caller's policy.
    """
    code = r"""
import ctypes, json, os, sys
m = os.uname().machine
nr = {'x86_64': 238, 'aarch64': 237, 'riscv64': 237}.get(m)
if nr is None:
    print(json.dumps({'status':'unsupported','arch':m})); raise SystemExit(0)
try:
    libc = ctypes.CDLL(None, use_errno=True)
    # bind a single node id from online list (avoid assuming node 0)
    raw = open('/sys/devices/system/node/online').read().strip()
    first = raw.split(',')[0].split('-')[0]
    nd = int(first)
    mask = ctypes.c_ulong(1 << nd if nd < 64 else 0)
    if nd >= 64:
        print(json.dumps({'status':'unsupported','node':nd})); raise SystemExit(0)
    rc = libc.syscall(ctypes.c_long(nr), ctypes.c_int(2),
                      ctypes.byref(mask), ctypes.c_ulong(65))
    e = ctypes.get_errno()
    if rc == 0:
        libc.syscall(ctypes.c_long(nr), ctypes.c_int(0), ctypes.byref(mask),
                     ctypes.c_ulong(0))
        print(json.dumps({'status':'ok','node':nd}))
    else:
        name = os.strerror(e)
        st = 'eperm' if e == 1 else 'error'
        print(json.dumps({'status':st,'errno':e,'error':name,'node':nd}))
except Exception as exc:
    print(json.dumps({'status':'error','error':str(exc)}))
"""
    try:
        p = subprocess.run([sys.executable, "-c", code],
                           capture_output=True, text=True, timeout=10)
        for line in reversed(p.stdout.strip().splitlines()):
            try:
                return json.loads(line)
            except ValueError:
                continue
        return {"status": "error", "error": (p.stderr or "")[-200:]}
    except (OSError, subprocess.TimeoutExpired) as e:
        return {"status": "error", "error": str(e)}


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
