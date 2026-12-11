"""Track 3 (WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1): NUMA-blind
DPL placement mode.

Blind mode removes DPL-imposed placement ONLY: ingest executors set
no affinity/mempolicy, scanners/indexers/workers are not node-pinned.
Shard ownership (one ingest process per shard, exclusive publisher,
own scanner + worker pool per shard) and all queue/publication/
recovery semantics are unchanged -- this test proves the placement
half by direct observation:

- during a slow DPL run in a driver subprocess, the test process
  samples every grandchild's Cpus_allowed_list by role (stack
  identified): aware mode restricts scanner/worker masks to node
  subsets; blind mode leaves the inherited (full) mask intact;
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


def _role_of(pid):
    try:
        st = subprocess.run(["eu-stack", "-p", str(pid)],
                            capture_output=True, text=True,
                            timeout=10).stdout
    except Exception:
        return "other"
    if "ring_numa_scanner" in st:
        return "scanner"
    if "ring_indexer" in st:
        return "indexer"
    if "fr_py_dpl_ingest" in st or "ring_numa_ingest" in st:
        return "ingest"
    if "ring_order" in st:
        return "orderer"
    if "fallow" in st:
        return "fallow"
    if "fr_py_claim" in st or "do_lockfree_claim" in st:
        return "worker"
    try:
        if len(os.listdir("/proc/%d/task" % pid)) > 1:
            return "ingest"
    except Exception:
        pass
    return "other"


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
        masks by role while it runs.  Returns (stdout, masks) with
        masks: pid -> (role, mask-set)."""
        report = os.path.join(self._tmp, "ingest-report.json")
        code = _DRIVER % (str(REPO / "python"), report, self.corpus,
                          kw, self.corpus)
        proc = subprocess.Popen(
            [sys.executable, "-c", code], stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True,
            start_new_session=True)
        masks = {}
        first_seen = {}
        role_tried = {}
        role_attempts = {}
        deadline = time.time() + 180
        while proc.poll() is None and time.time() < deadline:
            now = time.time()
            for pid in _descendants(proc.pid):
                if pid not in masks:
                    masks[pid] = ("other", None)
                    first_seen.setdefault(pid, now)
                # Refresh the mask EVERY sighting: a child pins itself
                # shortly after fork, so the discovery-time sample
                # races the pin and can read the inherited mask.
                try:
                    masks[pid] = (masks[pid][0],
                                  _mask_of("/proc/%d/status" % pid))
                except Exception:
                    pass
                # Ingest executor threads (sampled while they live).
                try:
                    tids = os.listdir("/proc/%d/task" % pid)
                except OSError:
                    tids = []
                if len(tids) > 1:
                    for t in tids:
                        key = (pid, int(t))
                        try:
                            masks[key] = ("ingest", _mask_of(
                                "/proc/%d/task/%s/status" % (pid, t)))
                        except Exception:
                            masks.setdefault(key, ("ingest", None))
            # One role identification per cycle: fewest-attempts
            # first (never starve later pids behind one unidentifiable
            # pid), and only for settled pids (age > 2 s) -- helpers
            # enter their C loops a moment after fork, so early
            # samples only see the Python prelude.
            pending = [p for p in _descendants(proc.pid)
                       if masks.get(p, ("other", None))[0] == "other"
                       and now - first_seen.get(p, now) > 2.0]
            if pending:
                pid = min(pending,
                          key=lambda p: (role_attempts.get(p, 0),
                                         first_seen.get(p, now)))
                if now - role_tried.get(pid, 0) > 0.4 or \
                        role_tried.get(pid, 0) == 0:
                    role_tried[pid] = now
                    role_attempts[pid] = role_attempts.get(pid, 0) + 1
                    role = _role_of(pid)
                    if role != "other" and pid in masks:
                        masks[pid] = (role, masks[pid][1])
                    elif role == "other" and pid in masks:
                        # Settled Python child with no C frames: worker.
                        try:
                            cmd = open("/proc/%d/cmdline" % pid,
                                       "rb").read()
                        except Exception:
                            cmd = b""
                        if b"python" in cmd:
                            masks[pid] = ("worker", masks[pid][1])
            time.sleep(0.1)
        out, _ = proc.communicate(timeout=30)
        self.assertEqual(proc.returncode, 0,
                         "driver failed: %s" % out[-2000:])
        return out, masks, report

    @staticmethod
    def _by_role(masks):
        out = {}
        for role, mask in masks.values():
            if mask is not None:
                out.setdefault(role, set()).add(frozenset(mask))
        return out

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
        by_role = self._by_role(masks)
        for needed in ("scanner", "worker"):
            self.assertIn(needed, by_role,
                          "no %s sampled (got %r)"
                          % (needed, sorted(by_role)))
            self.assertEqual(
                by_role[needed], {frozenset(self.parent_mask)},
                "blind mode restricted %s affinity: %r"
                % (needed, by_role[needed]))
        if "ingest" in by_role:
            self.assertEqual(by_role["ingest"],
                             {frozenset(self.parent_mask)})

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
        by_role = self._by_role(masks)
        for needed in ("scanner", "worker"):
            self.assertIn(needed, by_role,
                          "no %s sampled (got %r)"
                          % (needed, sorted(by_role)))
        # NOTE: on this fake-NUMA host every node's cpulist is 0-27,
        # so aware pinning is affinity-indistinguishable from blind
        # here; the report fields above are the aware-side proof.
        # What must hold regardless: pinning never widens the mask.
        for role, ms in by_role.items():
            for mm in ms:
                self.assertTrue(set(mm) <= self.parent_mask,
                                "aware %s mask widened beyond parent: %r"
                                % (role, sorted(mm)))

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
                self.assertGreater(
                    rep.get("set_mempolicy_success_total", 0), 0)


if __name__ == "__main__":
    unittest.main()
