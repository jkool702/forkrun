"""WO3 Phase A: DPL admission-window instrumentation diagnostics.

These tests pin that the runtime diagnostic switch
``FORKRUN_DPL_ADMISSION_STATS`` is observation-only:

* the switch-off report has no ``admission_window_stats`` field (existing
  schema/bytes unchanged) and produces byte-exact output;
* the switch-on report populates per-executor and aggregated admission
  counters/timings with internally consistent schema, and output stays
  byte-exact;
* admission-window behavior is unchanged (same claim/materialization
  totals, same bounded ``max_read_ahead_claims``, same effective window
  formula including the unknown-size ``claim_window`` cap).

The corpus is deliberately small and the slow UDF short so the test is
functional (not a benchmark) while still exercising full-window waits.
"""

import json
import os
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
_STAT_FIELDS = (
    "attempts",
    "immediate_proceed",
    "proceed_after_wait",
    "terminal_stop",
    "window_full_attempts",
    "window_full_observations",
    "cv_waits",
    "cv_timeouts",
    "cv_wakeups",
    "cv_errors",
    "mutex_wait_ns",
    "mutex_hold_ns",
    "cv_wait_ns",
    "wake_to_admit_count",
    "wake_to_admit_ns",
    "window_size_min",
    "window_size_max",
)


def _echo(batch):
    return batch.data


def _slow_echo(batch):
    time.sleep(0.005)
    return batch.data


def _expected_window(rep):
    L = max(int(rep["chunk_buffer_limit_effective"]), 4)
    gn = int(rep["shard_count"])
    ex = int(rep["executor_count"])
    w = gn * (L + 2) + 2 * ex + 4
    cw = int(rep["claim_window"])
    if cw:
        w = min(w, cw)
    return w


def _assert_consistent_stats(test, stats):
    test.assertEqual(stats["schema"], "dpl_admission_window_stats_v1")
    test.assertEqual(stats["executor_count"],
                     len(stats["per_executor"]))
    test.assertEqual(stats["effective_admission_window_size"],
                     _expected_window(stats))
    totals = stats["totals"]
    for field in _STAT_FIELDS:
        test.assertIn(field, totals)
        test.assertIn(field, stats["per_executor"][0])
        if field == "window_size_min":
            vals = [p[field] for p in stats["per_executor"] if p[field]]
            expected = min(vals) if vals else 0
        elif field == "window_size_max":
            expected = max(p[field] for p in stats["per_executor"])
        else:
            expected = sum(p[field] for p in stats["per_executor"])
        test.assertEqual(totals[field], expected,
                         "aggregate mismatch for %s" % field)
    test.assertEqual(
        totals["attempts"],
        totals["immediate_proceed"] + totals["proceed_after_wait"]
        + totals["terminal_stop"])
    test.assertEqual(totals["window_full_observations"],
                     totals["cv_waits"])
    test.assertEqual(
        totals["cv_waits"],
        totals["cv_wakeups"] + totals["cv_timeouts"] + totals["cv_errors"])
    test.assertLessEqual(totals["window_full_attempts"],
                         totals["attempts"])
    test.assertEqual(totals["wake_to_admit_count"],
                     totals["proceed_after_wait"])
    test.assertGreater(totals["attempts"], 0)
    test.assertGreater(totals["immediate_proceed"], 0)
    test.assertGreater(totals["mutex_hold_ns"], 0)


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplAdmissionWindowStats(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-adm-stats-")
        cls.data = b"".join(b"line %06d\n" % i for i in range(20000))
        cls.src = os.path.join(cls._tmp, "in.bin")
        with open(cls.src, "wb") as fh:
            fh.write(cls.data)

    def _run_map(self, *, stats_env, payload=None, source=None, nodes="@4",
                 q=_Q, extra_env=None):
        import forkrun

        fd, report = tempfile.mkstemp(dir=self._tmp, prefix="report-",
                                      suffix=".json")
        os.close(fd)
        saved = {}
        keys = ["FORKRUN_NUMA_INGEST_REPORT", "FORKRUN_DPL_ADMISSION_STATS"]
        if extra_env:
            keys.extend(extra_env)
        for k in keys:
            saved[k] = os.environ.get(k)
        os.environ["FORKRUN_NUMA_INGEST_REPORT"] = report
        if stats_env is None:
            os.environ.pop("FORKRUN_DPL_ADMISSION_STATS", None)
        else:
            os.environ["FORKRUN_DPL_ADMISSION_STATS"] = stats_env
        if extra_env:
            os.environ.update(extra_env)
        try:
            out = forkrun.map(payload or _echo, source or self.src,
                              nodes=nodes, workers=4, order="index",
                              dpl=True, dpl_q=str(q))
            got = b"".join(bytes(x) for x in out)
        finally:
            for k, v in saved.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
        with open(report) as fh:
            rep = json.load(fh)
        try:
            os.unlink(report)
        except OSError:
            pass
        return got, rep

    def test_switch_off_and_on_exact_with_schema(self):
        # Same slow workload both sides so full-window waits are exercised
        # and the off/on window behavior comparison is apples-to-apples.
        off_got, off_rep = self._run_map(stats_env=None,
                                         payload=_slow_echo)
        on_got, on_rep = self._run_map(stats_env="1",
                                       payload=_slow_echo)
        self.assertEqual(off_got, self.data)
        self.assertEqual(on_got, self.data)
        self.assertEqual(on_got, off_got)

        self.assertNotIn("admission_window_stats", off_rep)
        self.assertIn("admission_window_stats", on_rep)
        stats = on_rep["admission_window_stats"]
        _assert_consistent_stats(self, stats)

        self.assertEqual(stats["executor_count"], 4)
        self.assertEqual(stats["shard_count"], 4)
        self.assertEqual(stats["claim_window"], 0)
        expected_w = _expected_window(stats)
        self.assertGreater(expected_w, 0)
        self.assertEqual(stats["totals"]["window_size_min"], expected_w)
        self.assertEqual(stats["totals"]["window_size_max"], expected_w)

        # Full-window path was actually exercised by the slow UDF.
        self.assertGreater(stats["totals"]["cv_waits"], 0)
        self.assertGreater(stats["totals"]["window_full_attempts"], 0)
        self.assertGreater(stats["totals"]["cv_wait_ns"], 0)
        self.assertGreater(stats["totals"]["wake_to_admit_ns"], 0)

        # Existing report fields/semantics preserved across the switch.
        for key in ("total_claims", "total_acquired", "total_materialized",
                    "total_write_failures", "cancelled", "failed"):
            self.assertEqual(on_rep[key], off_rep[key], key)
        self.assertEqual(on_rep["total_acquired"], len(self.data))
        self.assertEqual(on_rep["total_materialized"], len(self.data))
        peak_off = off_rep["max_read_ahead_claims"]
        peak_on = on_rep["max_read_ahead_claims"]
        # Same window formula/bound; peak sampling can vary by scheduling.
        bound = expected_w + stats["executor_count"] + 4
        self.assertLessEqual(peak_off, bound)
        self.assertLessEqual(peak_on, bound)

    def test_unknown_size_window_cap_reported(self):
        data = b"".join(b"pipe-line %06d\n" % i for i in range(4000))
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
            got, rep = self._run_map(
                stats_env="1", payload=_slow_echo, source=rfd,
                nodes="@2", extra_env={"FR_DIST_TEST_WINDOW": "8"})
        finally:
            th.join(timeout=30)
            os.close(rfd)
        self.assertEqual(got, data)
        stats = rep["admission_window_stats"]
        _assert_consistent_stats(self, stats)
        self.assertEqual(stats["executor_count"], 2)
        self.assertEqual(stats["shard_count"], 2)
        self.assertEqual(stats["claim_window"], 8)
        self.assertEqual(stats["effective_admission_window_size"], 8)
        self.assertEqual(stats["totals"]["window_size_min"], 8)
        self.assertEqual(stats["totals"]["window_size_max"], 8)


if __name__ == "__main__":
    unittest.main()
