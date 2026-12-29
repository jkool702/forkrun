#!/usr/bin/env python3
"""rental_diag.py -- Tier-0 first-hour rental diagnostic pack.

Single authoritative implementation of the first-hour probes:
topology/SMT/cache, VM detection, kernel confounders
(numa_balancing, THP, governor), copy_file_range/sendfile rung probes
on the grader's candidate filesystems, and delegation to
placement_audit.py / stream_ceiling.py (subprocess, JSON passthrough)
so those instruments have exactly one implementation each.

Usage (from repo root on rental):
  python3 dev/supervisor/WO-...-G8-.../diag/rental_diag.py \
      [--probe-dirs /path1,/path2] [--quick] [--json-out FILE]
--quick skips the STREAM ceiling (still runs placement self-test).
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import resource_guard as _rg  # noqa: E402


def _read(p):
    try:
        return open(p).read().strip()
    except OSError:
        return None


def topology():
    out = {"nodes": {}, "smt_pairs": {}, "cpu_model": None,
           "hypervisor": None}
    for line in open("/proc/cpuinfo"):
        if line.startswith("model name") and out["cpu_model"] is None:
            out["cpu_model"] = line.split(":", 1)[1].strip()
        if line.startswith("hypervisor"):
            out["hypervisor"] = True
    out["hypervisor"] = out["hypervisor"] or (
        (_read("/sys/hypervisor/type") or "") not in ("", "none"))
    # SMT siblings from sysfs topology
    base = "/sys/devices/system/cpu/cpu0/topology"
    for cpu_dir in sorted(os.listdir("/sys/devices/system/cpu")):
        if not cpu_dir.startswith("cpu") or not cpu_dir[3:].isdigit():
            continue
        sib = _read(f"/sys/devices/system/cpu/{cpu_dir}/topology/thread_siblings_list")
        pkg = _read(f"/sys/devices/system/cpu/{cpu_dir}/topology/physical_package_id")
        core = _read(f"/sys/devices/system/cpu/{cpu_dir}/topology/core_id")
        if sib:
            out["smt_pairs"][cpu_dir] = {"siblings": sib, "package": pkg,
                                         "core": core}
    nbase = "/sys/devices/system/node"
    for name in sorted(os.listdir(nbase)):
        if name.startswith("node"):
            out["nodes"][name] = {
                "cpulist": _read(os.path.join(nbase, name, "cpulist")),
                "meminfo": _read(os.path.join(nbase, name, "meminfo")),
            }
    out["distance"] = _read(os.path.join(nbase, "distance"))
    out["dmi_product"] = _read("/sys/devices/virtual/dmi/id/product_name")
    out["dmi_sys_vendor"] = _read("/sys/devices/virtual/dmi/id/sys_vendor")
    return out


def kernel_confounders():
    steal = None
    for line in open("/proc/stat"):
        if line.startswith("cpu "):
            f = line.split()
            steal = int(f[8])  # steal jiffies (field 9 overall)
            break
    thp = _rg.thp_state()
    nb = _read("/proc/sys/kernel/numa_balancing")
    return {
        "numa_balancing": nb,
        "numa_balancing_enabled": nb == "1",
        "thp_enabled": _read("/sys/kernel/mm/transparent_hugepage/enabled"),
        "thp_shmem": _read("/sys/kernel/mm/transparent_hugepage/shmem_enabled"),
        "thp_effective": thp["thp_effective"],
        "thp_shmem_effective": thp["thp_shmem_effective"],
        "thp_writable": thp["thp_writable"],
        "governor_cpu0": _read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"),
        # THP on shmem (single-file review): pwrite-allocated memfd
        # pages only get huge folios under shmem_enabled=always/
        # within_size; madvise-on-VMA does not apply to pwrite.
        # Sampled again post-run by the babysitter if a THP delta
        # between modes is suspected.
        "shmem_huge_kb": next((l.split()[1] for l in open("/proc/meminfo")
                               if l.startswith("ShmemHugePages:")), None),
        "cpu_steal_jiffies": steal,
        "loadavg": _read("/proc/loadavg"),
        "kernel": " ".join(os.uname()),
    }


def _fs_of(path):
    best = None
    for line in open("/proc/mounts"):
        p = line.split()
        mnt, fstype = p[1], p[2]
        if path == mnt or path.startswith(mnt.rstrip("/") + "/"):
            if best is None or len(mnt) > len(best[0]):
                best = (mnt, fstype)
    return best[1] if best else None


def rung_probe(directory, nbytes=32 * 1024 * 1024):
    """CFR/sendfile/read+pwrite file <-> memfd on this filesystem."""
    res = {"dir": directory, "fs": _fs_of(os.path.abspath(directory))}
    src = os.path.join(directory, ".diag-rung-src.bin")
    try:
        with open(src, "wb") as f:
            f.write(b"d" * nbytes)
    except OSError as e:
        res["error"] = f"src write: {e}"
        return res
    fd = os.open(src, os.O_RDONLY)
    mfd = os.memfd_create("diag-rung")
    try:
        t0 = time.perf_counter()
        try:
            n = os.copy_file_range(fd, mfd, nbytes)
            res["cfr_file_to_memfd"] = {"ok": n == nbytes, "bytes": n,
                                        "MBps": round(nbytes / (time.perf_counter() - t0) / 1e6), "error": None}
        except OSError as e:
            res["cfr_file_to_memfd"] = {"ok": False, "errno": e.errno,
                                        "error": e.strerror}
    finally:
        os.close(fd)
        os.close(mfd)
    fd = os.open(src, os.O_RDONLY)
    mfd = os.memfd_create("diag-rung2")
    try:
        t0 = time.perf_counter()
        try:
            n = os.sendfile(mfd, fd, 0, nbytes)
            res["sendfile_file_to_memfd"] = {"ok": n == nbytes, "bytes": n,
                                             "MBps": round(nbytes / (time.perf_counter() - t0) / 1e6)}
        except OSError as e:
            res["sendfile_file_to_memfd"] = {"ok": False, "errno": e.errno,
                                             "error": e.strerror}
    finally:
        os.close(fd)
        os.close(mfd)
    # read+pwrite baseline (single thread)
    fd = os.open(src, os.O_RDONLY)
    mfd = os.memfd_create("diag-rung3")
    try:
        t0 = time.perf_counter()
        got = 0
        while got < nbytes:
            b = os.read(fd, 1 << 20)
            if not b:
                break
            mv = memoryview(b)
            while mv:
                w = os.pwrite(mfd, mv, got)
                mv = mv[w:]
                got += w
        dt = time.perf_counter() - t0
        res["read_pwrite_file_to_memfd"] = {"ok": got == nbytes,
                                            "MBps": round(nbytes / dt / 1e6)}
    finally:
        os.close(fd)
        os.close(mfd)
        os.unlink(src)
    return res


def _run_json(argv, timeout=900):
    p = subprocess.run([sys.executable] + argv, capture_output=True,
                       text=True, timeout=timeout)
    try:
        return json.loads(p.stdout)
    except (ValueError, json.JSONDecodeError):
        return {"ok": False, "rc": p.returncode,
                "stderr_tail": p.stderr[-500:]}


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--probe-dirs", default="/dev/shm,/tmp")
    ap.add_argument("--quick", action="store_true",
                    help="skip STREAM ceiling (rung probes + placement self-test still run)")
    ap.add_argument("--json-out")
    args = ap.parse_args(argv)
    probe_dirs = [d for d in args.probe_dirs.split(",") if d]
    out = {
        "topology": topology(),
        "kernel_confounders": kernel_confounders(),
        "environment": _rg.environment_capture(),
        "probe_dirs": [
            {**_rg.disk_stats(d),
             "quota": _rg.quota_best_effort(d),
             "backing_fs": _rg.backing_fs(d)}
            for d in probe_dirs],
        "rung_probes": [rung_probe(d) for d in probe_dirs],
        "placement_self_test": _run_json(
            [os.path.join(HERE, "placement_audit.py"), "--self-test"], 120),
    }
    if not args.quick:
        out["stream_ceiling"] = _run_json(
            [os.path.join(HERE, "stream_ceiling.py")], 1200)
    print(json.dumps(out, indent=1, sort_keys=True))
    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(out, f, indent=1, sort_keys=True)
    # Headline lines for the babysitter log
    nc = out["kernel_confounders"]
    print(f"DIAG numa_balancing={nc['numa_balancing']} "
          f"thp_effective={nc.get('thp_effective')} "
          f"thp_shmem_effective={nc.get('thp_shmem_effective')} "
          f"thp_writable={nc.get('thp_writable')} "
          f"governor={nc['governor_cpu0']} steal_jiffies={nc['cpu_steal_jiffies']} "
          f"mempolicy_probe={out['environment'].get('set_mempolicy_probe')}",
          file=sys.stderr)
    for r in out["rung_probes"]:
        c = r.get("cfr_file_to_memfd") or {}
        print(f"DIAG fs={r.get('fs')} dir={r.get('dir')} "
              f"cfr_ok={c.get('ok')} cfr={c.get('MBps')}MBps err={c.get('error') or c.get('errno')}",
              file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
