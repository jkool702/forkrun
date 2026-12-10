"""G6: combined queue -> F-NUMA1 admission-pressure transition with
ingest death during the metadata-window wait (Python cells).

One uninterrupted production run per cell, driven by the shared
controller in UNIT_TESTS/g6_controller.py (same fixture as the Bash LN
section): queue DENY with metadata evaluation skipped, scanner release,
queue PASS / F-NUMA1 DENY at major 2048, producer thread verified
blocked in the real poll() (test-only observer trace + /proc syscall),
SIGKILL of the exact original ingest PID, exactly one attach-v1
replacement through the production `_poll_ingest_once` supervisor,
replacement re-blocked on the same window, metadata hold released,
single EOF sentinel, byte-exact output.

These cells need the g6 test substrate (observer + scanner interlocks,
built by UNIT_TESTS/build_dpl_g6_artifacts.sh), passed via
$FORKRUN_G6_TEST_LIB. Without it they SKIP — never a silent pass.
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
CONTROLLER = os.path.join(REPO, "UNIT_TESTS", "g6_controller.py")
G6_LIB = os.environ.get("FORKRUN_G6_TEST_LIB", "")


def _run_cell(test, frontend, queue_kill=False):
    test.assertTrue(os.path.isfile(CONTROLLER),
                    f"g6 controller missing: {CONTROLLER}")
    test.assertTrue(os.path.isfile(G6_LIB),
                    f"g6 test substrate missing: {G6_LIB}")
    with tempfile.TemporaryDirectory(prefix="g6py-") as wd:
        result = os.path.join(wd, "result.json")
        argv = [sys.executable, CONTROLLER,
                "--workdir", wd, "--result", result,
                "--frontend", frontend, "--py-lib", G6_LIB,
                "--repo", REPO]
        if queue_kill:
            argv.append("--queue-kill")
        proc = subprocess.run(argv, timeout=600,
                              stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        test.assertEqual(proc.returncode, 0,
                         f"g6 cell {frontend} failed (workdir {wd}):\n"
                         f"{proc.stdout[-4000:]}")
        data = json.load(open(result))
        test.assertTrue(data["pass"], f"g6 result not pass: {data['checks']}")
        c = data["checks"]
        test.assertTrue(c["output_byte_exact"])
        test.assertEqual(c["eof_publish_count"], 1)
        test.assertTrue(c["pidfile_exactly_two"])
        test.assertTrue(c["head_publish_union_complete"])


WRAP_CONTROLLER = os.path.join(REPO, "UNIT_TESTS", "g7b_wrap_controller.py")


def _run_wrap_cell(test, frontend):
    """G7B: 12000 majors (2.93 meta-ring traversals), F-hold episode,
    kill at verified frontier >4096, one attach, byte-exact, EOF=1."""
    test.assertTrue(os.path.isfile(WRAP_CONTROLLER))
    with tempfile.TemporaryDirectory(prefix="g7bpy-") as wd:
        result = os.path.join(wd, "result.json")
        argv = [sys.executable, WRAP_CONTROLLER,
                "--workdir", wd, "--result", result,
                "--frontend", frontend, "--py-lib", G6_LIB,
                "--repo", REPO, "--hold-f", "--kill-after-major", "5000"]
        proc = subprocess.run(argv, timeout=900,
                              stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        test.assertEqual(proc.returncode, 0,
                         f"g7b wrap cell {frontend} failed:\n"
                         f"{proc.stdout[-4000:]}")
        data = json.load(open(result))
        test.assertTrue(data["pass"], f"g7b result not pass: {data['checks']}")
        c = data["checks"]
        test.assertEqual(c["head_publish_total"], 12000)
        test.assertTrue(c["output_byte_exact"])
        test.assertEqual(c["eof_publish_count"], 1)


@unittest.skipUnless(G6_LIB and os.path.isfile(G6_LIB),
                     "needs FORKRUN_G6_TEST_LIB (g6 test substrate)")
class TestPythonG6CombinedPressure(unittest.TestCase):
    def test_locked_combined_pressure_restart(self):
        _run_cell(self, "python-locked")

    def test_stream_combined_pressure_restart(self):
        _run_cell(self, "python-stream")

    def test_locked_queue_only_blocked_death(self):
        _run_cell(self, "python-locked", queue_kill=True)

    def test_locked_wrap_around_recovery(self):
        _run_wrap_cell(self, "python-locked")

    def test_stream_wrap_around_recovery(self):
        _run_wrap_cell(self, "python-stream")


class TestG6ProductionSeparation(unittest.TestCase):
    def test_production_substrate_has_no_g6_observer(self):
        # The g6 observer/interlock strings must exist only in test
        # builds. The production substrate (when built) must not carry
        # them; absence of a built substrate is a skip, not a pass.
        import forkrun
        from forkrun._bindings import find_substrate
        path = find_substrate()
        if not os.path.isfile(path):
            self.skipTest("production substrate not built")
        with open(path, "rb") as f:
            blob = f.read()
        self.assertNotIn(b"FR_DIST_TEST_ADMISSION_TRACE", blob)
        self.assertNotIn(b"FR_TEST_QHOLD_ARM", blob)


if __name__ == "__main__":
    unittest.main()
