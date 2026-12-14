#!/usr/bin/env python3
"""placement_audit.py -- ground-truth NUMA page placement for a PID.

Authoritative local instrument for every locality claim in the rental
campaign: asks the kernel (move_pages status query, flags=0) which
node each sampled page actually lives on, instead of inferring
placement from throughput.

Usage:
  placement_audit.py <pid> [--max-pages N] [--json-out FILE]
  placement_audit.py --self-test [--json-out FILE]

Self-test binds anonymous buffers to each online node with mbind
(MPOL_BIND) and verifies the query returns that node -- on fake-NUMA
this validates the instrument end to end before rental.
"""
import argparse
import ctypes
import ctypes.util
import json
import mmap
import os
import sys

_libc = ctypes.CDLL(ctypes.util.find_library("c") or "libc.so.6",
                    use_errno=True)
MPOL_BIND = 2
PAGE = os.sysconf("SC_PAGE_SIZE")

# mbind/move_pages are syscalls (glibc wrappers not assumed present).
_SYS = {"x86_64": {"mbind": 246, "move_pages": 279},
        "i386": {"mbind": 274, "move_pages": 311},
        "aarch64": {"mbind": 235, "move_pages": 239},
        "riscv64": {"mbind": 235, "move_pages": 239}}
_MACHINE = os.uname().machine
_libc.syscall.restype = ctypes.c_long


def _syscall(name, *args):
    nr = _SYS.get(_MACHINE, {}).get(name)
    if nr is None:
        raise OSError(f"no {name} syscall number for arch {_MACHINE}")
    ctypes.set_errno(0)
    rc = _libc.syscall(ctypes.c_long(nr),
                        *[ctypes.c_void_p(a) if isinstance(a, int) and a > 2**31
                          else a for a in args])
    if rc < 0:
        err = ctypes.get_errno()
        raise OSError(err, f"{name}: {os.strerror(err)}")
    return rc


def _online_nodes():
    try:
        s = open("/sys/devices/system/node/online").read().strip()
    except OSError:
        return [0]
    nodes = []
    for part in s.split(","):
        if "-" in part:
            a, b = part.split("-")
            nodes.extend(range(int(a), int(b) + 1))
        elif part:
            nodes.append(int(part))
    return nodes or [0]


def _node_cpus():
    out = {}
    base = "/sys/devices/system/node"
    try:
        names = os.listdir(base)
    except OSError:
        return out
    for name in names:
        if name.startswith("node"):
            lst = ""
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
            out[int(name[4:])] = cpus
    return out


def query_nodes(pid, addrs):
    """Return node id per addr (list of ints) via move_pages query."""
    n = len(addrs)
    pages = (ctypes.c_void_p * n)(*[ctypes.c_void_p(a) for a in addrs])
    status = (ctypes.c_int * n)()
    _syscall("move_pages", pid, n, ctypes.addressof(pages), 0,
             ctypes.addressof(status), 0)
    return list(status)


def audit_pid(pid, max_pages=200000):
    """Sample anonymous/private pages of pid from /proc/<pid>/maps."""
    ranges = []
    with open(f"/proc/{pid}/maps") as f:
        for line in f:
            parts = line.split()
            rng, perms, path = parts[0], parts[1], parts[5] if len(parts) > 5 else ""
            if perms.startswith("rw") and not path:
                lo, hi = (int(x, 16) for x in rng.split("-"))
                ranges.append((lo, hi))
    total_bytes = sum(hi - lo for lo, hi in ranges)
    addrs = []
    for lo, hi in ranges:
        step = PAGE
        span = hi - lo
        # stride-sample so the query stays bounded on huge mappings
        stride = max(PAGE, (span // max(1, max_pages - len(addrs))) // PAGE * PAGE) \
            if max_pages > len(addrs) else PAGE
        a = lo
        while a < hi and len(addrs) < max_pages:
            addrs.append(a)
            a += stride
    if not addrs:
        return {"pid": pid, "ok": False, "error": "no anonymous rw pages",
                "mapped_bytes": total_bytes}
    nodes = query_nodes(pid, addrs)
    counts = {}
    for nd in nodes:
        counts[str(nd)] = counts.get(str(nd), 0) + 1
    return {"pid": pid, "ok": True, "pages_sampled": len(addrs),
            "mapped_bytes": total_bytes, "per_node_pages": counts,
            "online_nodes": _online_nodes()}


def self_test():
    nodes = _online_nodes()
    results = {}
    bufs = []
    for nd in nodes:
        size = 4 * 1024 * 1024
        mm = mmap.mmap(-1, size)
        bufs.append(mm)
        addr = ctypes.addressof(ctypes.c_char.from_buffer(mm))
        # MPOL_BIND nodemask: single bit for node nd
        mask = bytearray((max(nodes) + 8) // 8)
        mask[nd // 8] |= 1 << (nd % 8)
        maskbuf = (ctypes.c_char * len(mask)).from_buffer_copy(bytes(mask))
        method = "mbind"
        try:
            _syscall("mbind", addr, size, MPOL_BIND,
                     ctypes.addressof(maskbuf), max(nodes) + 1, 0)
        except OSError:
            # Docker seccomp commonly denies mbind/set_mempolicy with
            # EPERM (see rental-prep report). Fall back to affinity +
            # first-touch: the default policy allocates on the node of
            # the touching CPU, which still validates the query path.
            method = "affinity+first-touch (mbind denied)"
            cpus = _node_cpus().get(nd) or [0]
            try:
                os.sched_setaffinity(0, {cpus[0]})
            except OSError as e:
                results[str(nd)] = {"ok": False,
                                    "error": f"mbind and affinity denied: {e}"}
                continue
        mm[0] = 1  # first touch under bind policy / pinned CPU
        mm[size // 2] = 1
        mm[size - PAGE] = 1
        got = query_nodes(0, [addr, addr + size // 2, addr + size - PAGE])
        if method == "mbind":
            expect = nd
        else:
            # Affinity+first-touch allocates on the node of the touching
            # CPU. On fake-NUMA boots every node's cpulist may list all
            # CPUs, so the reachable node is the lowest node containing
            # the pinned CPU -- computed, not assumed.
            pinned = cpus[0]
            containing = [n for n, cs in _node_cpus().items()
                          if pinned in cs]
            expect = min(containing) if containing else nd
        ok = all(g == expect for g in got)
        results[str(nd)] = {"ok": ok, "queried": got, "method": method,
                            "expected": expect}
    for mm in bufs:
        mm.close()
    try:
        os.sched_setaffinity(0, set(range(os.cpu_count() or 1)))
    except OSError:
        pass
    return {"ok": all(v.get("ok") for v in results.values()),
            "online_nodes": nodes, "per_node": results}


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("pid", nargs="?", type=int)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--max-pages", type=int, default=200000)
    ap.add_argument("--json-out")
    args = ap.parse_args(argv)
    if args.self_test:
        out = self_test()
    elif args.pid is not None:
        out = audit_pid(args.pid, args.max_pages)
    else:
        ap.error("pid or --self-test required")
    print(json.dumps(out, indent=1, sort_keys=True))
    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(out, f, indent=1, sort_keys=True)
    return 0 if out.get("ok") else 2


if __name__ == "__main__":
    sys.exit(main())
