#!/usr/bin/env python3
"""placement_audit.py -- ground-truth NUMA page placement for a PID.

Authoritative local instrument for every locality claim in the rental
campaign: asks the kernel (move_pages status query, flags=0) which
node each sampled page actually lives on, instead of inferring
placement from throughput.

Usage:
  placement_audit.py <pid> [--max-pages N] [--json-out FILE]
  placement_audit.py <pid> --memfd-fd [FD] [--json-out FILE]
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
# Numbers verified against kernel headers (FULLDRY review fix: x86_64
# mbind was 246=kexec_load, i386 move_pages was 311):
#   x86_64: asm/unistd_64.h mbind=237 move_pages=279
#   i386:   asm/unistd_32.h mbind=274 move_pages=317
#   generic (aarch64/riscv64): asm-generic/unistd.h mbind=235 move_pages=239
_SYS = {"x86_64": {"mbind": 237, "move_pages": 279},
        "i386": {"mbind": 274, "move_pages": 317},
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


def _classify(path):
    if not path:
        return "anon"
    if "memfd:" in path:
        return "memfd"
    return "file"


# Errnos that legitimately occur on hole-punched / not-present pages
# (fallow PUNCH_HOLE regions, untouched sparse ranges): ENOENT, EFAULT.
# Any other per-page errno is UNEXPECTED and fails the audit outright
# (FULLDRY round-4 review fix — a blanket 50% threshold masked them).
_ACCEPTABLE_ERRNOS = {2, 14}


def _summarize(statuses):
    """Split move_pages statuses into valid node counts and errors.
    Negative values are per-page errors (-errno), NEVER node ids
    (FULLDRY review fix: they were counted as nodes with ok=true)."""
    counts, errors = {}, {}
    for nd in statuses:
        if nd >= 0:
            counts[str(nd)] = counts.get(str(nd), 0) + 1
        else:
            errors[str(-nd)] = errors.get(str(-nd), 0) + 1
    return counts, errors


def _audit_ok(counts, errors, total):
    valid = sum(counts.values())
    unexpected = {e: n for e, n in errors.items()
                  if int(e) not in _ACCEPTABLE_ERRNOS}
    n_err = sum(errors.values())
    ok = valid > 0 and not unexpected and n_err <= valid
    return ok, unexpected


def audit_pid(pid, max_pages=200000):
    """Sample pages of pid from /proc/<pid>/maps, memfd mappings first.

    The DPL destination is a shared memfd: pwrite faults its pages on
    the writer's node, but only processes that MAP the memfd expose
    those addresses in maps (workers/scanners do; the pwrite-only
    ingest process may not). Audit a mapping pid this way, or use
    --memfd-fd to audit the memfd file itself via /proc/<pid>/fd.
    Per-class breakdown is always reported; page errors (e.g. holes
    punched by fallow) are accounted separately, never as nodes."""
    by_class = {"memfd": [], "anon": [], "file": []}
    with open(f"/proc/{pid}/maps") as f:
        for line in f:
            parts = line.split()
            rng, perms, path = parts[0], parts[1], parts[5] if len(parts) > 5 else ""
            if perms.startswith("rw"):
                lo, hi = (int(x, 16) for x in rng.split("-"))
                by_class[_classify(path)].append((lo, hi))
    total_bytes = sum(hi - lo for rs in by_class.values() for lo, hi in rs)
    sampled = {}   # class -> [addrs]
    addrs, tags = [], []
    for cls in ("memfd", "anon", "file"):
        mine = []
        for lo, hi in by_class[cls]:
            span = hi - lo
            budget = max_pages - len(addrs)
            if budget <= 0:
                break
            stride = max(PAGE, (span // max(1, budget)) // PAGE * PAGE)
            a = lo
            while a < hi and len(addrs) < max_pages:
                addrs.append(a)
                tags.append(cls)
                mine.append(a)
                a += stride
        sampled[cls] = mine
    if not addrs:
        return {"pid": pid, "ok": False, "error": "no rw pages in any class",
                "mapped_bytes": total_bytes}
    nodes = query_nodes(pid, addrs)
    counts, errors = _summarize(nodes)
    classes = {}
    for cls in ("memfd", "anon", "file"):
        idx = [i for i, t in enumerate(tags) if t == cls]
        if idx:
            c, e = _summarize([nodes[i] for i in idx])
            classes[cls] = {"sampled": len(idx), "per_node_pages": c,
                            "page_errors": e}
    valid = sum(counts.values())
    n_err = sum(errors.values())
    _ok, _unexpected = _audit_ok(counts, errors, len(addrs))
    return {"pid": pid,
            "ok": _ok,
            "pages_sampled": len(addrs), "valid_pages": valid,
            "page_errors": errors, "unexpected_page_errors": _unexpected,
            "error_fraction": n_err / max(1, len(addrs)),
            "mapped_bytes": total_bytes, "per_node_pages": counts,
            "memfd_pages_sampled": len(sampled["memfd"]),
            "classes": classes,
            "online_nodes": _online_nodes()}


def audit_memfd_fd(pid, fd_hint=-1, max_pages=200000):
    """Audit the actual memfd file behind /proc/<pid>/fd[/<fd_hint>].

    Opens the memfd (largest memfd:/fd if fd_hint<0), mmaps it in THIS
    process and queries our own mapping — this measures the shared
    DPL destination's physical pages regardless of whether the target
    process maps it. Holes (fallow-punched ranges) report as page
    errors and are accounted, not silently counted."""
    fd_dir = f"/proc/{pid}/fd"
    cands = []
    for name in os.listdir(fd_dir):
        try:
            link = os.readlink(os.path.join(fd_dir, name))
        except OSError:
            continue
        if "memfd:" in link:
            cands.append(int(name))
    if fd_hint >= 0:
        cands = [fd_hint] if fd_hint in cands else []
    if not cands:
        return {"pid": pid, "ok": False,
                "error": "no memfd fds found in /proc/<pid>/fd"}
    best = None
    for fd in cands:
        try:
            f = open(f"/proc/{pid}/fd/{fd}", "rb")
            size = os.fstat(f.fileno()).st_size
        except OSError:
            continue
        if best is None or size > best[1]:
            best = (fd, size, f)
        else:
            f.close()
    if best is None or best[1] == 0:
        return {"pid": pid, "ok": False, "error": "memfd candidate empty"}
    fd, size, f = best
    # libc mmap directly: python mmap object + from_buffer requires a
    # writable buffer, but the memfd is mapped PROT_READ here.
    _libc.mmap.restype = ctypes.c_void_p
    _libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int,
                           ctypes.c_int, ctypes.c_int, ctypes.c_long]
    PROT_READ, MAP_SHARED = 1, 0x01
    base = _libc.mmap(None, size, PROT_READ, MAP_SHARED, f.fileno(), 0)
    if not base or base == ctypes.c_void_p(-1).value:
        f.close()
        return {"pid": pid, "ok": False, "error": "mmap of memfd failed"}
    stride = max(PAGE, (size // max(1, max_pages)) // PAGE * PAGE)
    addrs = [base + a for a in range(0, size, stride)][:max_pages]
    # Fault sampled pages into our mapping first: move_pages query on
    # a not-present page returns -ENOENT even when the file page is
    # resident in page cache.
    for a in addrs:
        try:
            _ = ctypes.c_char.from_address(a).value
        except Exception:
            pass
    statuses = query_nodes(0, addrs) if addrs else []
    counts, errors = _summarize(statuses)
    _libc.munmap(ctypes.c_void_p(base), size)
    f.close()
    valid = sum(counts.values())
    n_err = sum(errors.values())
    _ok, _unexpected = _audit_ok(counts, errors, len(addrs))
    return {"pid": pid, "fd": fd, "size_bytes": size, "mode": "memfd-fd",
            "ok": _ok,
            "pages_sampled": len(addrs), "valid_pages": valid,
            "page_errors": errors, "unexpected_page_errors": _unexpected,
            "error_fraction": n_err / max(1, len(addrs)),
            "per_node_pages": counts, "online_nodes": _online_nodes()}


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
            # True only if the mbind path itself was exercised on every
            # node (affinity+first-touch fallback reports method honestly
            # but does not validate mbind; FULLDRY review fix).
            "mbind_ok": all(v.get("method") == "mbind" and v.get("ok")
                            for v in results.values()),
            "online_nodes": nodes, "per_node": results}


def scan_memfd(max_pages=200000, min_size=1 * 2**30):
    """Find the largest live memfd (>= min_size) across all processes
    and audit it via fd mode. Babysitter entry point during a long
    DPL cell: no PID hunting required."""
    # Identify the actual DPL input memfd by engine name:
    # "forkrun_input" (bash ring_memfd_create_main) and
    # "forkrun_ingress" (python substrate ingress memfd) — either is
    # DPL evidence. Largest-any-memfd is only a fallback and is flagged
    # unidentified (round-4 review fix: an unrelated large memfd must
    # never pass as DPL evidence). Identified inputs are candidates at
    # any size >=64MiB (admission windows keep early-cell memfds
    # smaller than min_size); the size threshold gates only fallbacks.
    best_input = best_any = None
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        pid = int(name)
        if pid == os.getpid():
            continue
        try:
            fds = os.listdir(f"/proc/{pid}/fd")
        except OSError:
            continue
        for fdname in fds:
            try:
                link = os.readlink(f"/proc/{pid}/fd/{fdname}")
                if "memfd:" not in link:
                    continue
                size = os.stat(f"/proc/{pid}/fd/{fdname}").st_size
            except OSError:
                continue
            cand = (pid, int(fdname), size, link)
            if ("forkrun_input" in link or "forkrun_ingress" in link) \
                    and size >= 64 * 2**20:
                if best_input is None or size > best_input[2]:
                    best_input = cand
            elif size >= min_size:
                if best_any is None or size > best_any[2]:
                    best_any = cand
    best = best_input or best_any
    if best is None:
        return {"ok": False, "mode": "scan-memfd",
                "error": f"no live memfd >= {min_size} bytes found"}
    pid, fd, size, link = best
    out = audit_memfd_fd(pid, fd, max_pages)
    out["scan"] = {"pid": pid, "fd": fd, "size_bytes": size, "link": link,
                   "identified_input": best_input is not None}
    if best_input is None:
        out["ok"] = False
        out["error"] = ("no forkrun_input/forkrun_ingress memfd found; "
                        "audited largest other memfd instead — NOT DPL "
                        "evidence")
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("pid", nargs="?", type=int)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--memfd-fd", nargs="?", const=-1, type=int, default=None,
                    help="audit the memfd behind /proc/<pid>/fd[/<fd>] "
                         "(largest memfd fd if omitted); requires pid")
    ap.add_argument("--scan-memfd", action="store_true",
                    help="find the largest live memfd across all "
                         "processes and audit it (babysitter entry point)")
    ap.add_argument("--min-memfd-mb", type=int, default=1024,
                    help="scan-memfd minimum memfd size in MiB (default 1024)")
    ap.add_argument("--max-pages", type=int, default=200000)
    ap.add_argument("--json-out")
    args = ap.parse_args(argv)
    if args.self_test:
        out = self_test()
    elif args.scan_memfd:
        out = scan_memfd(args.max_pages, args.min_memfd_mb * 2**20)
    elif args.pid is not None and args.memfd_fd is not None:
        out = audit_memfd_fd(args.pid, args.memfd_fd, args.max_pages)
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
