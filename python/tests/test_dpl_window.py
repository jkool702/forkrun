"""H1 regression: DPL read-ahead (next_claim - next_publish) is bounded.

Single-flight publication means capacity backpressure gates only the
publisher walker; without the alloc-side window, the other executors
materialize unboundedly ahead of publication (memfd Shmem grows to
source size behind a stalled consumer). The window is
W = global_nodes*L + num_executors claims (L = live
chunk_buffer_limit, floor 4); peak ahead may exceed W by at most the
executor count (check-then-alloc race across threads). The report's
max_read_ahead_claims makes the peak observable.

Deterministic stall: run map() in a subprocess, SIGSTOP every helper
process EXCEPT the multithreaded ingest host (executor pthreads live
there; scanners/indexers/workers are single-threaded children).
Publication then stalls on capacity while executors keep claiming --
exactly the unbounded-growth shape. After CONT the run completes and
the recorded peak must satisfy the bound. Unfixed, the peak would be
the whole claim count (300 here).
"""

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))
_SUBSTRATE = REPO / "python" / "forkrun" / "libforkrun_python.so"
_Q = 65536
_CHUNKS = 300


def _children(pid):
    out = []
    try:
        with open("/proc/%d/task/%d/children" % (pid, pid)) as fh:
            out = [int(x) for x in fh.read().split()]
    except OSError:
        pass
    return out


def _threads(pid):
    try:
        with open("/proc/%d/status" % pid) as fh:
            for line in fh:
                if line.startswith("Threads:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
@unittest.skipUnless(Path("/proc").exists(), "needs /proc")
class TestDplReadAheadWindow(unittest.TestCase):
    def test_peak_read_ahead_bounded_under_stall(self):
        tmp = tempfile.mkdtemp(prefix="dpl-window-")
        src = os.path.join(tmp, "in.bin")
        # ~300 claims of line records.
        _line = b"line %06d " + b"x" * 80 + b"\n"
        with open(src, "wb") as fh:
            data = b"".join(_line % i for i in range(220000))
            fh.write(data)
        nclaims = (len(data) + _Q - 1) // _Q
        self.assertGreater(nclaims, 100)
        report = os.path.join(tmp, "report.json")
        script = os.path.join(tmp, "run_map.py")
        with open(script, "w") as fh:
            fh.write(
                "import sys, time\n"
                "sys.path.insert(0, %r)\n"
                "import forkrun\n"
                "def slow(b):\n"
                "    time.sleep(0.01)\n"
                "    return b.data\n"
                "out = forkrun.map(slow, %r, nodes='@4', workers=4,"
                " order='index', dpl=True, dpl_q=%r)\n"
                "print(len(b''.join(bytes(x) for x in out)))\n"
                % (str(REPO / "python"), src, str(_Q)))
        env = dict(os.environ)
        env["FORKRUN_NUMA_INGEST_REPORT"] = report
        proc = subprocess.Popen(
            [sys.executable, script], env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        stopped = []
        try:
            # Wait until helpers exist, then stop all but the ingest host.
            deadline = time.time() + 30
            ingest_pid = None
            while time.time() < deadline:
                kids = _children(proc.pid)
                threaded = [k for k in kids if _threads(k) >= 3]
                if threaded and len(kids) >= 4:
                    ingest_pid = threaded[0]
                    break
                if proc.poll() is not None:
                    break
                time.sleep(0.05)
            if ingest_pid is None:
                self.skipTest("could not identify ingest host process")
            for kid in _children(proc.pid):
                if kid != ingest_pid:
                    try:
                        os.kill(kid, signal.SIGSTOP)
                        stopped.append(kid)
                    except OSError:
                        pass
            # Let executors run into the window and park.
            time.sleep(2.0)
        finally:
            for kid in stopped:
                try:
                    os.kill(kid, signal.SIGCONT)
                except OSError:
                    pass
        out, err = proc.communicate(timeout=180)
        self.assertEqual(proc.returncode, 0, "stderr tail: %s" % err[-2000:])
        self.assertEqual(int(out.strip()), len(data))
        with open(report) as fh:
            rep = json.load(fh)
        peak = rep.get("max_read_ahead_claims")
        self.assertIsNotNone(peak, "report missing max_read_ahead_claims")
        # W = gn*(L+2) + 2*executors + 4 = 4*6 + 8 + 4 = 36;
        # peak <= W + executors (+slack).
        self.assertLessEqual(peak, 36 + 4 + 4,
                             "peak read-ahead %r exceeds window bound "
                             "(report: %s)" % (peak, rep))
        # Byte counters ride along (gauntlet suggestion).
        for key in ("zc_cfr_bytes", "zc_splice_bytes",
                    "zc_pipe_data_bytes", "zc_fallback_bytes",
                    "placement_degraded", "attach_mode"):
            self.assertIn(key, rep)


if __name__ == "__main__":
    unittest.main()
