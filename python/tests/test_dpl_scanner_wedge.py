"""Track 1 (WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1): the DPL
scanner commit-loop wedge.

Reproduction (measured on the pre-fix substrate, 7 wedges in ~57 reps
of this shape): Python-locked DPL@4 discard map over a large file
intermittently wedges permanently: one node's scanner frozen in the
flush-wait loop (write_idx frozen, usleep(100)), that node's workers
spinning in fr_py_claim, publish pinned at scan_claim_major + 2048.

Root cause (established from live state capture): the scanner's
commit path writes `active_waiters` tokens to the semaphore-mode
evfd_data_arr[node].  active_waiters can transiently read ~2^32
(engine cleanup_waiter_state's guarded fetch_sub races across
processes sharing the field with the shim's popcount mirror), so one
commit deposits ~4e9 wake tokens.  The shim's claim wait drained
with `while (sys_read(...) > 0)` -- on a semaphore eventfd each read
returns 1 and decrements by 1, so a worker must read billions of
tokens before EAGAIN: trapped in the drain, never claiming, while
the scanner's flush wait needs read_idx progress from exactly those
workers.  Observed live: evfd-count 4,140,664,346 on the wedged
node's data eventfd, 0 on healthy nodes.

Fix: fr_py_claim_wait_poll (python/forkrun/_shim.c) consumes ONE
token per eventfd per wake.  The eventfd is a wake hint; the caller
rechecks authoritative state, and poll re-wakes immediately if the
counter is still nonzero.  Mirrors the engine overshoot drain.

This test is a liveness soak: N consecutive completions of the
wedged cell shape, each in a subprocess with a timeout so a wedge
fails the test instead of hanging the suite.  Pre-fix it wedges
with high probability (measured ~12% per 10 GiB rep); post-fix the
drain bound makes the trap unreachable.
"""

import os
import shutil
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

# 10 GiB discard reps measured ~1.7 s; wedge onset is a race whose
# exposure scales with run time, so the soak keeps the measured shape.
_SIZE = 10 * 1024 ** 3
_REPS = 30
_REP_TIMEOUT = 60

_DRIVER = r"""
import sys, time
sys.path.insert(0, %r)
import forkrun
def _discard(b):
    return None
t0 = time.time()
out = forkrun.map(_discard, %r, nodes="@4", workers=14, dpl=True,
                  dpl_nodes="", dpl_q="2097152", order="index")
print("DONE %%.2f batches=%%d" %% (time.time() - t0, len(out)), flush=True)
"""


def _make_corpus(path, size):
    block = b"".join(b"line %08d\n" % i for i in range(10000))
    reps = size // len(block) + 1
    with open(path, "wb") as fh:
        for _ in range(reps):
            fh.write(block)
    with open(path, "r+b") as fh:
        fh.truncate(size)


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplScannerWedge(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-wedge-")
        cls.corpus = os.path.join(cls._tmp, "big.txt")
        cls._have_corpus = False
        try:
            free = shutil.disk_usage(cls._tmp).free
        except OSError:
            free = 0
        if free >= _SIZE + (2 << 30):
            _make_corpus(cls.corpus, _SIZE)
            cls._have_corpus = True

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def test_dpl_discard_soak_never_wedges(self):
        if not self._have_corpus:
            self.skipTest("insufficient tmp space for the 10 GiB corpus")
        code = _DRIVER % (str(REPO / "python"), self.corpus)
        for rep in range(1, _REPS + 1):
            proc = subprocess.Popen(
                [sys.executable, "-c", code],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, start_new_session=True)
            try:
                out, _ = proc.communicate(timeout=_REP_TIMEOUT)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait(timeout=10)
                self.fail(
                    "rep %d wedged (>%ds): the scanner commit-loop "
                    "wedge is back" % (rep, _REP_TIMEOUT))
            self.assertEqual(
                proc.returncode, 0,
                "rep %d failed rc=%d: %s" % (rep, proc.returncode,
                                             out[-2000:]))
            self.assertIn("DONE", out)

    def test_dpl_ordered_echo_is_byte_exact(self):
        """Companion exactness check on the same path (small corpus):
        ordered DPL collect must reproduce the input byte-for-byte."""
        small = os.path.join(self._tmp, "small.txt")
        data = b"".join(b"line %06d\n" % i for i in range(20000))
        with open(small, "wb") as fh:
            fh.write(data)
        import forkrun
        out = forkrun.map(lambda b: b.data, small, nodes="@4",
                          workers=4, dpl=True, dpl_q="2097152",
                          order="index")
        self.assertEqual(b"".join(bytes(x) for x in out), data)


if __name__ == "__main__":
    unittest.main()
