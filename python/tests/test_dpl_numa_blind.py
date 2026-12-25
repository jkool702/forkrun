"""Track 3 (WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1): NUMA-blind
DPL placement mode.

Blind mode removes DPL-imposed placement ONLY: ingest executors set
no affinity/mempolicy, scanners/indexers/workers are not node-pinned.
Shard ownership (one ingest process per shard, exclusive publisher,
own scanner + worker pool per shard) and all queue/publication/
recovery semantics are unchanged -- this test proves the placement
half by direct observation:

- during a slow DPL run in a driver subprocess, the test process
  samples every grandchild's Cpus_allowed_list (refreshed every
  sighting): blind mode must leave every descendant's inherited
  mask intact (role-free assertion -- see NOTE at _mask_of;
  aware-side affinity is indistinguishable on this fake host
  where every node's cpulist is the full set, so the DPL report
  carries the aware proof);
- ingest executors proven by the DPL report (their threads live
  only for the ingest phase): blind = zero mempolicy calls,
  affinity_ok/mempolicy_ok 0, placement_mode numa-blind;
- attestation mode_code polled live from the driver via
  fr_py_dpl_launch: 1 aware, 2 blind;
- byte-exact ordered output in both modes;
- Bash frontend: report placement + mempolicy totals, byte-exact.

Fake-NUMA only: semantics (no imposed placement), never physical
locality or performance deltas.  Note: on this host every fake
node's cpulist is the full CPU set, so aware pinning cannot be
distinguished by affinity masks here -- the aware-side proof is
the DPL report (affinity_ok/mempolicy_ok/calls) plus attestation.
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))

_SUBSTRATE = REPO / "python" / "forkrun" / "libforkrun_python.so"

_DRIVER = r"""
import ctypes, os, sys, threading, time
sys.path.insert(0, %r)
os.environ["FORKRUN_NUMA_INGEST_REPORT"] = %r
import forkrun
from forkrun._bindings import load

def _slow(b):
    time.sleep(0.1)
    return b.data

lib = load()
modes = set()
stop = threading.Event()
def _poll():
    while not stop.is_set():
        try:
            out = (ctypes.c_uint64 * 14)()
            if lib.fr_py_dpl_launch(out) == 0 and out[0] == 1:
                modes.add(int(out[5]))
        except Exception:
            pass
        time.sleep(0.05)
pt = threading.Thread(target=_poll, daemon=True)
pt.start()
out = forkrun.map(_slow, %r, nodes="@4", workers=8, dpl=True,
                  order="index", lines=5000, **%r)
stop.set()
exact = b"".join(bytes(x) for x in out) == open(%r, "rb").read()
print("T3RESULT exact=%%s modes=%%s" %% (exact, sorted(modes)), flush=True)
"""


def _cpulist_to_set(s):
    out = set()
    for part in str(s).strip().split(","):
        if "-" in part:
            a, b = part.split("-", 1)
            out.update(range(int(a), int(b) + 1))
        elif part:
            out.add(int(part))
    return out


def _parent_affinity():
    for line in open("/proc/self/status"):
        if line.startswith("Cpus_allowed_list"):
            return _cpulist_to_set(line.split(":", 1)[1])
    return set()


def _node_cpulists():
    nodes = []
    base = "/sys/devices/system/node"
    try:
        names = sorted(d for d in os.listdir(base) if d.startswith("node"))
    except OSError:
        return nodes
    for n in names:
        try:
            nodes.append(_cpulist_to_set(open(
                os.path.join(base, n, "cpulist")).read()))
        except (OSError, ValueError):
            pass
    return nodes


def _descendants(root):
    kids = []
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            st = open("/proc/%s/stat" % d).read().rsplit(") ", 1)[-1].split()
            if int(st[1]) == root:
                kids.append(int(d))
        except Exception:
            pass
    return kids


def _mask_of(path):
    for line in open(path):
        if line.startswith("Cpus_allowed_list"):
            return _cpulist_to_set(line.split(":", 1)[1])
    return None


# NOTE: an earlier version of this test identified children by role
# via eu-stack sampling.  That proved load-fragile (it passed
# standalone but failed inside the nested release suite, where stack
# sampling races pipeline startup).  The blind assertion is now
# role-free: EVERY descendant mask must equal the parent mask, which
# subsumes scanner/worker/indexer/ingest pinning without naming
# processes.


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplNumaBlind(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-blind-")
        cls.corpus = os.path.join(cls._tmp, "in.txt")
        # 64 MiB (32 DPL chunks): large enough that the reactor forks
        # the full per-node pipeline (helpers spawn on backlog demand;
        # a tiny corpus legitimately never forks most of them).
        block = b"".join(b"line %08d\n" % i for i in range(100000))
        cls.data = block * 48
        with open(cls.corpus, "wb") as fh:
            fh.write(cls.data)
        cls.parent_mask = _parent_affinity()
        cls._multi = sum(1 for c in _node_cpulists()
                         if c & cls.parent_mask) >= 2

    def _run_sampled(self, **kw):
        """Spawn the slow driver; sample its children's affinity
        masks while it runs.  Returns (stdout, masks, report) with
        masks: pid|(pid,tid) -> final mask-set."""
        report = os.path.join(self._tmp, "ingest-report.json")
        code = _DRIVER % (str(REPO / "python"), report, self.corpus,
                          kw, self.corpus)
        proc = subprocess.Popen(
            [sys.executable, "-c", code], stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True,
            start_new_session=True)
        masks = {}
        deadline = time.time() + 240
        while proc.poll() is None and time.time() < deadline:
            for pid in _descendants(proc.pid):
                # Refresh the mask EVERY sighting: a child pins itself
                # shortly after fork, so the discovery-time sample
                # races the pin and can read the inherited mask.
                # Record the SET of masks ever observed per pid: a
                # pinned child passes through inherited->pinned, so
                # the assertion below uses the FINAL mask per pid
                # (last sighting overwrites), matching settled state.
                try:
                    masks[pid] = _mask_of("/proc/%d/status" % pid)
                except Exception:
                    masks.setdefault(pid, None)
                # Ingest executor threads (sampled while they live).
                try:
                    tids = os.listdir("/proc/%d/task" % pid)
                except OSError:
                    tids = []
                if len(tids) > 1:
                    for t in tids:
                        key = (pid, int(t))
                        try:
                            masks[key] = _mask_of(
                                "/proc/%d/task/%s/status" % (pid, t))
                        except Exception:
                            masks.setdefault(key, None)
            time.sleep(0.1)
        out, _ = proc.communicate(timeout=30)
        self.assertEqual(proc.returncode, 0,
                         "driver failed: %s" % out[-2000:])
        return out, masks, report

    @staticmethod
    def _mask_summary(masks):
        """(distinct pids sampled, set of final masks over all
        sampled processes and ingest threads)."""
        pids = {k for k in masks if isinstance(k, int)}
        seen = {frozenset(m) for m in masks.values() if m is not None}
        return len(pids), seen

    def test_blind_imposes_no_placement_and_attests_mode2(self):
        if not self._multi:
            self.skipTest("parent affinity spans <2 NUMA nodes")
        out, masks, report = self._run_sampled(dpl_numa_blind=True)
        self.assertIn("exact=True", out)
        self.assertIn("modes=[2]", out,
                      "live attestation must be mode 2 (blind): %s"
                      % out[-300:])
        with open(report) as fh:
            rep = json.load(fh)
        self.assertEqual(rep.get("placement_mode"), "numa-blind")
        self.assertEqual(rep.get("set_mempolicy_success_total"), 0)
        for nd in rep["nodes"]:
            self.assertEqual(nd["set_mempolicy_calls"], 0)
            self.assertEqual(nd["affinity_ok"], 0)
            self.assertEqual(nd["mempolicy_ok"], 0)
        # Role-free blind proof: EVERY descendant process/thread
        # sampled must carry exactly the inherited parent mask.
        # Any imposed pin (scanner/worker/indexer/ingest) would
        # show up as a restricted final mask.
        npids, seen = self._mask_summary(masks)
        self.assertGreaterEqual(
            npids, 11,
            "too few descendants sampled (%d) -- pipeline did not run"
            % npids)
        self.assertEqual(
            seen, {frozenset(self.parent_mask)},
            "blind mode restricted some descendant affinity: %r"
            % ([sorted(m) for m in seen],))

    def test_aware_still_pins_and_attests_mode1(self):
        if not self._multi:
            self.skipTest("parent affinity spans <2 NUMA nodes")
        out, masks, report = self._run_sampled()
        self.assertIn("exact=True", out)
        self.assertIn("modes=[1]", out,
                      "live attestation must be mode 1 (aware): %s"
                      % out[-300:])
        with open(report) as fh:
            rep = json.load(fh)
        self.assertEqual(rep.get("placement_mode"), "numa-aware")
        self.assertGreater(rep.get("set_mempolicy_success_total", 0), 0)
        for nd in rep["nodes"]:
            self.assertEqual(nd["affinity_ok"], 1)
            self.assertEqual(nd["mempolicy_ok"], 1)
            self.assertGreaterEqual(nd["set_mempolicy_calls"], 1)
        npids, seen = self._mask_summary(masks)
        self.assertGreaterEqual(npids, 11,
                                "too few descendants sampled (%d)"
                                % npids)
        # NOTE: on this fake-NUMA host every node's cpulist is 0-27,
        # so aware pinning is affinity-indistinguishable from blind
        # here; the report fields above are the aware-side proof.
        # What must hold regardless: pinning never widens the mask.
        for mm in seen:
            self.assertTrue(set(mm) <= self.parent_mask,
                            "aware mask widened beyond parent: %r"
                            % (sorted(mm),))

    def test_mempolicy_eperm_degrades_not_fails(self):
        """Docker's default seccomp denies set_mempolicy (EPERM) --
        proven by CI dispatch (rental-prep Track A).  DPL must
        degrade to affinity-only placement, loudly, instead of
        failing the whole run.  Simulated here with an LD_PRELOAD
        syscall shim returning EPERM for SYS_set_mempolicy only."""
        gcc = shutil.which("gcc") or shutil.which("cc")
        if not gcc:
            self.skipTest("no C compiler for the EPERM shim")
        shim_src = os.path.join(self._tmp, "eperm_shim.c")
        shim_so = os.path.join(self._tmp, "eperm_shim.so")
        with open(shim_src, "w") as fh:
            fh.write(r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/syscall.h>
typedef long (*syscall_fn)(long, ...);
static syscall_fn real_syscall_fn;
long syscall(long n, ...) {
    if (n == SYS_set_mempolicy) { errno = EPERM; return -1; }
    if (!real_syscall_fn)
        real_syscall_fn = (syscall_fn)dlsym(RTLD_NEXT, "syscall");
    va_list ap; va_start(ap, n);
    unsigned long a1 = va_arg(ap, unsigned long);
    unsigned long a2 = va_arg(ap, unsigned long);
    unsigned long a3 = va_arg(ap, unsigned long);
    unsigned long a4 = va_arg(ap, unsigned long);
    unsigned long a5 = va_arg(ap, unsigned long);
    unsigned long a6 = va_arg(ap, unsigned long);
    va_end(ap);
    return real_syscall_fn(n, a1, a2, a3, a4, a5, a6);
}
""")
        build = subprocess.run(
            [gcc, "-shared", "-fPIC", "-O2", "-o", shim_so, shim_src, "-ldl"],
            capture_output=True, text=True, timeout=120)
        if build.returncode != 0:
            self.skipTest("EPERM shim build failed: %s"
                          % build.stderr[-300:])
        report = os.path.join(self._tmp, "eperm-report.json")
        code = (
            "import sys\n"
            "sys.path.insert(0, %r)\n"
            "import forkrun\n"
            "data = open(%r, 'rb').read()\n"
            "out = forkrun.map(lambda b: b.data, %r, nodes='@4', "
            "workers=4, dpl=True, order='index')\n"
            "print('EXACT', b''.join(bytes(x) for x in out) == data)\n"
            % (str(REPO / "python"), self.corpus, self.corpus))
        env = dict(os.environ)
        env["LD_PRELOAD"] = shim_so
        env["FORKRUN_NUMA_INGEST_REPORT"] = report
        proc = subprocess.run([sys.executable, "-c", code], env=env,
                              capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0,
                         "EPERM run failed: %s" % proc.stderr[-1500:])
        self.assertIn("EXACT True", proc.stdout)
        self.assertIn("EPERM", proc.stderr,
                      "degradation was not logged: %s"
                      % proc.stderr[-800:])
        with open(report) as fh:
            rep = json.load(fh)
        for nd in rep["nodes"]:
            self.assertEqual(nd["mempolicy_ok"], 0)
            self.assertEqual(nd["affinity_ok"], 1)

    def test_blind_requires_dpl_and_multinode(self):
        import forkrun

        def _slow(b):
            return b.data

        with self.assertRaises(ValueError):
            forkrun.map(_slow, self.corpus, dpl_numa_blind=True)
        with self.assertRaises(ValueError):
            forkrun.map(_slow, self.corpus, nodes=1, dpl=True,
                        dpl_numa_blind=True)

    def test_bash_blind_report_and_exactness(self):
        frun = REPO / "frun.bash"
        if not frun.exists():
            self.skipTest("frun.bash missing")
        for label, blind in (("blind", True), ("aware", False)):
            report = os.path.join(self._tmp, "report-%s.json" % label)
            outp = os.path.join(self._tmp, "out-%s.bin" % label)
            flag = " --dpl-numa-blind" if blind else ""
            cmd = (
                ". ./frun.bash; "
                "export FORKRUN_NUMA_INGEST=distributed-pwrite-lazy "
                "FORKRUN_NUMA_INGEST_CLAIM=2097152 "
                "FORKRUN_NUMA_INGEST_REPORT=%s; "
                "frun --nodes=@4%s -k -j 4 -s cat" % (report, flag))
            with open(self.corpus, "rb") as fin, \
                    open(outp, "wb") as fout:
                proc = subprocess.run(
                    ["bash", "-c", cmd], cwd=str(REPO), stdin=fin,
                    stdout=fout, stderr=subprocess.PIPE, text=True,
                    timeout=300)
            self.assertEqual(proc.returncode, 0,
                             "%s bash run failed: %s"
                             % (label, proc.stderr[-1500:]))
            with open(outp, "rb") as fh:
                self.assertEqual(fh.read(), self.data)
            with open(report) as fh:
                rep = json.load(fh)
            if blind:
                self.assertEqual(rep.get("placement_mode"), "numa-blind")
                self.assertTrue(rep.get("numa_blind"))
                self.assertEqual(rep.get("set_mempolicy_success_total"), 0)
                for nd in rep["nodes"]:
                    self.assertEqual(nd["set_mempolicy_calls"], 0)
            else:
                self.assertEqual(rep.get("placement_mode"), "numa-aware")
                # Aware placement must either succeed or be ATTESTED as
                # degraded: Docker/seccomp environments EPERM
                # set_mempolicy (success_total stays 0) and the engine
                # reports placement_degraded instead of failing --
                # that is the honest aware outcome there, not a blind
                # leak (placement_mode above still proves awareness).
                self.assertTrue(
                    rep.get("set_mempolicy_success_total", 0) > 0
                    or rep.get("placement_degraded"),
                    "aware arm neither succeeded mempolicy nor "
                    "attested degradation: %r" % {k: rep.get(k) for k in
                    ("placement_mode", "placement_degraded",
                     "set_mempolicy_success_total",
                     "set_mempolicy_attempts_total")})


if __name__ == "__main__":
    unittest.main()
