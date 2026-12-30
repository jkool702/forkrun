"""WO-DPL-PER-EXECUTOR-ACCOUNTING regression tests.

The global per-claim accounting atomics in distributed_pwrite_lazy.c
were removed in favour of post-join aggregation of the existing
per-executor statistics. These tests pin:

* the standalone deterministic accounting matrix (including failure,
  cancellation, cutoff, attach with inherited baseline, and exact
  acquired/materialized/published reconciliation);
* end-to-end DPL reports through the production substrate: report
  totals equal the input length, per-executor byte/claim sums agree
  with the global report, and output remains byte-exact across the
  empty/single/partial/multi/shard/high-concurrency matrix.
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))
_SUBSTRATE = REPO / "python" / "forkrun" / "libforkrun_python.so"
_C_TEST = REPO / "test_dpl_per_executor_accounting.c"


def _echo(batch):
    return bytes(batch.data)


def _corpus(target):
    line = b"record-%08d-abcdefghijklmnopqrstuvwxyz\n"
    out = bytearray()
    i = 0
    while len(out) < target:
        chunk = line % i
        out.extend(chunk[:target - len(out)])
        i += 1
    return bytes(out)


class TestStandaloneAccountingMatrix(unittest.TestCase):
    """Compile and run the deterministic C matrix against the real
    distributed_pwrite_lazy.c entry point (stubbed placement seam)."""

    def test_c_accounting_matrix(self):
        tmp = tempfile.mkdtemp(prefix="dpl-acc-")
        try:
            exe = os.path.join(tmp, "test_dpl_per_executor_accounting")
            build = subprocess.run(
                ["gcc", "-O1", "-g", "-pthread",
                 "-DFR_DIST_TEST_STUB_SETUP", "-I", str(REPO),
                 str(_C_TEST), "-o", exe],
                capture_output=True, text=True)
            self.assertEqual(build.returncode, 0,
                             f"gcc failed:\n{build.stderr[-4000:]}")
            env = dict(os.environ)
            env["TMPDIR"] = tmp
            run = subprocess.run([exe], env=env, timeout=120,
                                 capture_output=True, text=True)
            self.assertEqual(run.returncode, 0,
                             f"C matrix failed:\n{run.stdout[-4000:]}\n"
                             f"{run.stderr[-4000:]}")
            self.assertIn("ALL DPL PER-EXECUTOR ACCOUNTING CHECKS PASSED",
                          run.stdout)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplReportAccountingMatrix(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-acc-py-")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def _run(self, name, data, q, nodes, workers, **kw):
        import forkrun
        src = os.path.join(self._tmp, name + ".bin")
        with open(src, "wb") as fh:
            fh.write(data)
        fd, report = tempfile.mkstemp(dir=self._tmp, prefix=name + "-",
                                      suffix=".json")
        os.close(fd)
        prev = os.environ.get("FORKRUN_NUMA_INGEST_REPORT")
        os.environ["FORKRUN_NUMA_INGEST_REPORT"] = report
        try:
            out = forkrun.map(_echo, src, nodes=nodes, workers=workers,
                              order="index", dpl=True, dpl_q=str(q), **kw)
            got = b"".join(bytes(x) for x in out)
        finally:
            if prev is None:
                os.environ.pop("FORKRUN_NUMA_INGEST_REPORT", None)
            else:
                os.environ["FORKRUN_NUMA_INGEST_REPORT"] = prev
        with open(report) as fh:
            rep = json.load(fh)
        return got, rep

    def _assert_report(self, rep, data, executors, q, claims):
        self.assertEqual(rep["executor_count"], executors)
        self.assertEqual(rep["num_nodes"], executors)
        self.assertEqual(rep["Q"], q)
        self.assertEqual(rep["total_claims"], claims)
        self.assertEqual(rep["total_acquired"], len(data))
        self.assertEqual(rep["total_materialized"], len(data))
        self.assertEqual(rep["total_write_failures"], 0)
        self.assertEqual(rep["cancelled"], 0)
        self.assertEqual(rep["failed"], 0)
        self.assertEqual(rep["attach_mode"], 0)
        self.assertEqual(rep["claim_base"], 0)
        self.assertEqual(rep["claim_origin"], 0)
        self.assertEqual(len(rep["nodes"]), executors)
        self.assertEqual(
            sum(n["bytes_acquired"] for n in rep["nodes"]), len(data))
        self.assertEqual(
            sum(n["bytes_materialized"] for n in rep["nodes"]), len(data))
        self.assertEqual(
            sum(n["claims_acquired"] for n in rep["nodes"]), claims)
        for n in rep["nodes"]:
            self.assertEqual(n["started"], 1)
            self.assertEqual(n["bytes_acquired"], n["bytes_materialized"])

    def _case(self, name, target, q, nodes, workers, executors, claims,
              **kw):
        data = _corpus(target)
        got, rep = self._run(name, data, q, nodes, workers, **kw)
        self.assertEqual(got, data, f"{name}: output mismatch")
        self._assert_report(rep, data, executors, q, claims)

    def test_empty_file(self):
        self._case("empty", 0, 4096, "@2", 2, 2, 0)

    def test_single_chunk(self):
        self._case("single", 4096, 4096, "@2", 2, 2, 1)

    def test_partial_final_chunk(self):
        self._case("partial", 4096 + 137, 4096, "@2", 2, 2, 2)

    def test_multi_chunk_multi_executor(self):
        self._case("multi", 5 * 8192 + 123, 8192, "@4", 4, 4, 6)

    def test_multiple_logical_shards(self):
        self._case("shards", 10 * 4096 + 17, 4096, "@8", 8, 8, 11,
                   dpl_numa_blind=True)

    def test_high_executor_shard_concurrency(self):
        # 8 logical executors and a partial final chunk; the standalone
        # C matrix additionally exercises 16 executors directly.
        self._case("high-concurrency", 65 * 2048 + 77, 2048,
                   "@8", 8, 8, 66, dpl_numa_blind=True)


if __name__ == "__main__":
    unittest.main()
