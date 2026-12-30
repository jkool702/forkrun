"""WO2 DPL known-size regular-file FAA allocator correctness tests.

The known-size (finite-ticket) path allocates absolute claim indices via
fetch-and-add.  These tests pin:

* the complete known-size matrix (empty, sub-chunk, exact one chunk,
  exact multi-chunk, multi + partial final, fewer chunks than executors,
  executors >> chunks);
* multiple logical shard counts and oversharding (including a selected
  subset of a larger global logical space);
* high executor concurrency and repeated executions (duplicate/missing
  claim detection via exact byte output, claim count and per-node sums);
* zero-copy and pread-only transfer variants stay exact;
* fresh inherited source offset is reset to byte 0;
* attach/restart with a nonzero inherited frontier (claim_base/origin);
* the standalone C proof harness (capacity/overflow/selection/FAA/CAS
  window/terminal/metadata bounds);
* existing unknown-size stream behavior is unchanged (pipe exactness).

All assertions check byte-exact output plus the DPL ingest report's
accounting fields; claim identity/range uniqueness and OOB metadata are
checked directly by the C harness.
"""

import ctypes
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))

_SUBSTRATE = REPO / "python" / "forkrun" / "libforkrun_python.so"
_Q = 4096


def _echo(b):
    return b.data


def _corpus(size):
    """Deterministic line-oriented corpus of exactly `size` bytes."""
    if size <= 0:
        return b""
    line = b"record-%08d-abcdefghijklmnopqrstuvwxyz0123456789\n"
    out = bytearray()
    i = 0
    while len(out) < size:
        b = line % i
        out.extend(b[:size - len(out)])
        i += 1
    return bytes(out)


def _read_report(path):
    with open(path) as fh:
        return json.load(fh)


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplKnownSizeMatrix(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-faa-py-")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def _run_map(self, data, nodes="@4", workers=None, q=_Q, **kw):
        import forkrun

        fd, path = tempfile.mkstemp(dir=self._tmp, prefix="in-",
                                     suffix=".bin")
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
        rfd, report = tempfile.mkstemp(dir=self._tmp, prefix="rep-",
                                       suffix=".json")
        os.close(rfd)
        prev = os.environ.get("FORKRUN_NUMA_INGEST_REPORT")
        os.environ["FORKRUN_NUMA_INGEST_REPORT"] = report
        try:
            kw.setdefault("dpl", True)
            kw.setdefault("order", "index")
            if q is not None:
                kw["dpl_q"] = str(q)
            out = forkrun.map(_echo, path, nodes=nodes,
                              workers=workers or 4, **kw)
            got = b"".join(bytes(x) for x in out)
        finally:
            if prev is None:
                os.environ.pop("FORKRUN_NUMA_INGEST_REPORT", None)
            else:
                os.environ["FORKRUN_NUMA_INGEST_REPORT"] = prev
        rep = None
        if os.path.exists(report):
            try:
                rep = _read_report(report)
            except (OSError, ValueError):
                rep = None
        return got, rep

    def _assert_exact_report(self, rep, data, executors, q=_Q,
                             node_ids=None, attach_mode=None):
        self.assertIsNotNone(rep, "DPL ingest report missing")
        expected_claims = (len(data) + q - 1) // q
        self.assertEqual(rep["total_claims"], expected_claims)
        self.assertEqual(rep["total_acquired"], len(data))
        self.assertEqual(rep["total_materialized"], len(data))
        self.assertEqual(rep["total_write_failures"], 0)
        self.assertEqual(rep["cancelled"], 0)
        self.assertEqual(rep["failed"], 0)
        self.assertEqual(rep["executor_count"], executors)
        self.assertEqual(rep["num_nodes"], executors)
        self.assertEqual(rep["Q"], q)
        self.assertIs(rep["one_shared_memfd"], True)
        self.assertIs(rep["ordered_publication"], True)
        self.assertEqual(len(rep["nodes"]), executors)
        expected_nodes = (list(node_ids) if node_ids is not None
                          else list(range(executors)))
        self.assertEqual(sorted(n["node"] for n in rep["nodes"]),
                         sorted(expected_nodes))
        for nd in rep["nodes"]:
            self.assertEqual(nd["started"], 1)
            self.assertEqual(nd["write_failures"], 0)
        self.assertEqual(
            sum(n["claims_acquired"] for n in rep["nodes"]),
            expected_claims)
        self.assertEqual(
            sum(n["bytes_acquired"] for n in rep["nodes"]), len(data))
        self.assertEqual(
            sum(n["bytes_materialized"] for n in rep["nodes"]), len(data))
        if attach_mode is not None:
            self.assertEqual(rep["attach_mode"], attach_mode)

    def test_known_size_boundary_matrix(self):
        Q = _Q
        cases = [
            ("empty", 0, "@4", 4, 0),
            ("shorter_than_chunk", Q - 1, "@4", 4, 1),
            ("exactly_one_chunk", Q, "@4", 4, 1),
            ("multiple_exact_chunks", 3 * Q, "@4", 4, 3),
            ("multiple_chunks_partial_final", 3 * Q + 1234, "@4", 4, 4),
            ("fewer_chunks_than_executors", Q, "@8", 8, 1),
            ("executors_much_greater_than_chunks", 123, "@16", 16, 1),
        ]
        for label, size, nodes, workers, expected_claims in cases:
            with self.subTest(case=label):
                data = _corpus(size)
                got, rep = self._run_map(data, nodes=nodes,
                                         workers=workers)
                self.assertEqual(got, data)
                n = int(nodes[1:])
                self._assert_exact_report(rep, data, n)
                self.assertEqual(rep["total_claims"], expected_claims)

    def test_logical_shard_counts_and_oversharding(self):
        data = _corpus(5 * _Q + 777)
        for n, nodes in ((2, "@2"), (4, "@4"), (8, "@8"), (16, "@16")):
            with self.subTest(nodes=nodes):
                got, rep = self._run_map(data, nodes=nodes, workers=n)
                self.assertEqual(got, data)
                self._assert_exact_report(rep, data, n)

    def test_noncontiguous_selected_subset_of_global_logical_space(self):
        data = _corpus(4 * _Q + 99)
        got, rep = self._run_map(data, nodes="@8", workers=8,
                                 dpl_nodes="1,3,5,7")
        self.assertEqual(got, data)
        self._assert_exact_report(rep, data, 4, node_ids=[1, 3, 5, 7])

    def test_high_executor_concurrency_repeated_exact(self):
        # 16 logical executors over 65 claims (oversharded on a 4-node
        # host); repeated runs exercise ticket interleavings.
        data = _corpus(64 * _Q + 4321)
        for rep_i in range(3):
            with self.subTest(rep=rep_i):
                got, rep = self._run_map(data, nodes="@16", workers=16)
                self.assertEqual(got, data)
                self._assert_exact_report(rep, data, 16)

    def test_repeated_executions_no_duplicate_or_missing_claims(self):
        data = _corpus(17 * _Q + 99)
        for rep_i in range(5):
            with self.subTest(rep=rep_i):
                got, rep = self._run_map(data, nodes="@8", workers=8)
                self.assertEqual(got, data)
                self._assert_exact_report(rep, data, 8)

    def test_transfer_variants_known_size(self):
        data = _corpus(3 * _Q + 17)
        for label, kw in (
            ("zero_copy", {"dpl_zero_copy": True}),
            ("pread_only", {"dpl_pread_only": True}),
        ):
            with self.subTest(variant=label):
                got, rep = self._run_map(data, nodes="@4", workers=4, **kw)
                self.assertEqual(got, data)
                self._assert_exact_report(rep, data, 4)

    def test_fresh_nonzero_inherited_source_offset_is_reset(self):
        import forkrun

        data = _corpus(2 * _Q + 55)
        fd, path = tempfile.mkstemp(dir=self._tmp, prefix="off-",
                                     suffix=".bin")
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
        rfd, report = tempfile.mkstemp(dir=self._tmp, prefix="offrep-",
                                       suffix=".json")
        os.close(rfd)
        prev = os.environ.get("FORKRUN_NUMA_INGEST_REPORT")
        os.environ["FORKRUN_NUMA_INGEST_REPORT"] = report
        src_fd = os.open(path, os.O_RDONLY)
        try:
            os.lseek(src_fd, 13, os.SEEK_SET)
            out = forkrun.map(_echo, src_fd, nodes="@4", workers=4,
                              order="index", dpl=True, dpl_q=str(_Q))
            got = b"".join(bytes(x) for x in out)
        finally:
            os.close(src_fd)
            if prev is None:
                os.environ.pop("FORKRUN_NUMA_INGEST_REPORT", None)
            else:
                os.environ["FORKRUN_NUMA_INGEST_REPORT"] = prev
        self.assertEqual(got, data)
        rep = _read_report(report) if os.path.exists(report) else None
        self._assert_exact_report(rep, data, 4)

    def test_unknown_size_pipe_remains_exact(self):
        # Smoke guard only; the full bounded-window/CAS tests live in
        # test_dpl_pipe_resize.py and run unchanged alongside this suite.
        import forkrun

        data = _corpus(5 * _Q + 33)
        rfd, wfd = os.pipe()

        def feed():
            try:
                mv = memoryview(data)
                while mv:
                    n = os.write(wfd, mv[:65536])
                    mv = mv[n:]
            finally:
                os.close(wfd)

        th = threading.Thread(target=feed)
        th.start()
        try:
            out = forkrun.map(_echo, rfd, nodes="@4", workers=4,
                              order="index", dpl=True, dpl_q=str(_Q))
            got = b"".join(bytes(x) for x in out)
        finally:
            th.join(timeout=30)
            os.close(rfd)
        self.assertEqual(got, data)


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplKnownSizeAttach(unittest.TestCase):
    """Attach/restart starts at a nonzero absolute frontier (claim_base,
    claim_origin) and must still converge to exact full output."""

    def test_attach_after_nonzero_published_frontier(self):
        import forkrun
        from forkrun._bindings import get as _get_lib

        tmp = tempfile.mkdtemp(prefix="dpl-faa-attach-")
        self.addCleanup(shutil.rmtree, tmp, True)
        path = os.path.join(tmp, "in.bin")
        data = _corpus(60 * _Q + 123)
        with open(path, "wb") as fh:
            fh.write(data)
        report = os.path.join(tmp, "rep.json")
        pidfile = os.path.join(tmp, "pids")
        lib = _get_lib()

        def slow(b):
            time.sleep(0.02)
            return b.data

        result = {}

        def run():
            try:
                out = forkrun.map(slow, path, nodes="@4", workers=4,
                                  order="index", dpl=True,
                                  dpl_q=str(_Q))
                result["out"] = b"".join(bytes(x) for x in out)
            except BaseException as e:  # noqa: BLE001
                result["err"] = e

        prev_rep = os.environ.get("FORKRUN_NUMA_INGEST_REPORT")
        prev_pid = os.environ.get("FORKRUN_TEST_INGEST_PIDFILE")
        os.environ["FORKRUN_NUMA_INGEST_REPORT"] = report
        os.environ["FORKRUN_TEST_INGEST_PIDFILE"] = pidfile
        try:
            th = threading.Thread(target=run)
            th.start()
            # Find original ingest PID.
            pid = None
            deadline = time.time() + 20
            while time.time() < deadline and pid is None:
                try:
                    with open(pidfile) as fh:
                        vals = fh.read().split()
                    if vals:
                        pid = int(vals[0])
                except (OSError, ValueError):
                    pass
                if th.is_alive():
                    time.sleep(0.002)
                else:
                    break
            self.assertIsNotNone(pid, "ingest pid never appeared")
            # Wait until a strictly nonzero data frontier is published
            # (and EOF sentinel is not yet present).
            chosen = None
            buf = (ctypes.c_uint64 * 5)()
            deadline = time.time() + 20
            while time.time() < deadline and th.is_alive():
                if lib.fr_py_dpl_frontier(buf) == 0:
                    H, P, sent, smj, lag = (int(x) for x in buf)
                    if P >= 2 and sent == 0 and P < (len(data) + _Q - 1) // _Q:
                        chosen = P
                        break
                time.sleep(0.001)
            self.assertIsNotNone(chosen,
                                 "never observed nonzero unpublished frontier")
            try:
                os.kill(pid, signal.SIGSTOP)
            except ProcessLookupError:
                pass
            time.sleep(0.05)
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            th.join(60)
            self.assertFalse(th.is_alive(), "map() hung after ingest kill")
            self.assertNotIn("err", result, repr(result.get("err")))
        finally:
            if prev_rep is None:
                os.environ.pop("FORKRUN_NUMA_INGEST_REPORT", None)
            else:
                os.environ["FORKRUN_NUMA_INGEST_REPORT"] = prev_rep
            if prev_pid is None:
                os.environ.pop("FORKRUN_TEST_INGEST_PIDFILE", None)
            else:
                os.environ["FORKRUN_TEST_INGEST_PIDFILE"] = prev_pid
        self.assertEqual(result.get("out"), data)
        with open(pidfile) as fh:
            pids = fh.read().split()
        self.assertEqual(len(pids), 2,
                         "expected original + one attach replacement")
        rep = _read_report(report)
        self.assertEqual(rep["attach_mode"], 1)
        self.assertGreaterEqual(rep["claim_base"], 2)
        self.assertEqual(rep["claim_origin"], rep["claim_base"] * _Q)
        self.assertEqual(rep["total_claims"],
                         (len(data) + _Q - 1) // _Q)
        self.assertEqual(rep["total_acquired"], len(data))
        self.assertEqual(rep["total_materialized"], len(data))
        self.assertEqual(rep["failed"], 0)
        self.assertEqual(rep["cancelled"], 0)


class TestDplKnownSizeFaaCoreHarness(unittest.TestCase):
    """Build and run the standalone C proof harness (test-only)."""

    def test_c_core_harness(self):
        gcc = shutil.which("gcc")
        if not gcc:
            self.skipTest("gcc not available")
        tmp = tempfile.mkdtemp(prefix="dpl-faa-core-")
        self.addCleanup(shutil.rmtree, tmp, True)
        exe = os.path.join(tmp, "test_dpl_known_size_faa_core")
        src = REPO / "test_dpl_known_size_faa_core.c"
        proc = subprocess.run(
            [gcc, "-O1", "-g", "-Wall", "-Wextra", "-pthread",
             "-DFR_DIST_TEST_STUB_SETUP", str(src), "-o", exe],
            cwd=str(REPO), capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0,
                         "C harness build failed:\n" + proc.stderr[-4000:])
        run = subprocess.run([exe], capture_output=True, text=True,
                             timeout=120)
        self.assertEqual(
            run.returncode, 0,
            "C harness failed:\n" + run.stdout[-2000:]
            + run.stderr[-4000:])
        self.assertIn("ALL DPL KNOWN-SIZE FAA CORE CHECKS PASSED",
                      run.stdout)


if __name__ == "__main__":
    unittest.main()
