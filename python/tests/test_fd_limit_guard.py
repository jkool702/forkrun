"""G8 resource safety: RLIMIT_NOFILE guard in Python and Bash.

Focused estimator/decision tests plus real frontend runs under reduced
soft/hard limits. Failure must be explicit and precede any worker or
payload execution (no partial run).
"""
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))
_SUBSTRATE = REPO / "python" / "forkrun" / "libforkrun_python.so"
_FRUN = REPO / "frun.bash"


class TestFdGuardDecision(unittest.TestCase):
    def test_estimates_track_worker_scale(self):
        from forkrun import _fdguard as g
        with mock.patch.object(g, "_current_open_fds", return_value=20):
            e4 = g.estimate_required_fds(4, 1)
            e192 = g.estimate_required_fds(192, 4)
            e384 = g.estimate_required_fds(384, 4)
        self.assertLess(e4, 1024)
        # c2fbc196 operating envelope: w192 ~1-2k, w384 ~2-3k.
        self.assertGreater(e192, 1024)
        self.assertLessEqual(e192, 2048)
        self.assertGreater(e384, 2048)
        self.assertLessEqual(e384, 3072)
        self.assertGreater(e384, e192)

    def test_soft_vs_hard_insufficient_diagnostics(self):
        from forkrun import _fdguard as g
        with mock.patch.object(g, "_current_open_fds", return_value=0), \
                mock.patch.object(g.resource, "getrlimit",
                                  return_value=(100, 4096)):
            with self.assertRaises(RuntimeError) as cm:
                g.check_fd_budget(8, 1)
            msg = str(cm.exception)
            self.assertIn("soft limit 100", msg)
            self.assertIn("required", msg)
            self.assertIn("ulimit -n", msg)
        with mock.patch.object(g, "_current_open_fds", return_value=0), \
                mock.patch.object(g.resource, "getrlimit",
                                  return_value=(100, 100)):
            with self.assertRaises(RuntimeError) as cm:
                g.check_fd_budget(8, 1)
            msg = str(cm.exception)
            self.assertIn("hard limit 100", msg)
            self.assertIn("cannot be raised", msg)
        with mock.patch.object(g, "_current_open_fds", return_value=0), \
                mock.patch.object(g.resource, "getrlimit",
                                  return_value=(4096, 4096)):
            self.assertGreater(g.check_fd_budget(8, 1), 0)


_PY_DRIVER = r"""
import os, resource, sys, tempfile
sys.path.insert(0, %(repo)r)
src, marker, mode = sys.argv[1], sys.argv[2], sys.argv[3]
import forkrun
soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
if mode == "fits":
    limit = max(256, min(hard, 4096))
    resource.setrlimit(resource.RLIMIT_NOFILE, (limit, hard))
    w = 4
elif mode == "soft":
    low = min(1024, hard)
    resource.setrlimit(resource.RLIMIT_NOFILE, (low, hard))
    w = 192
else:
    low = min(128, hard)
    resource.setrlimit(resource.RLIMIT_NOFILE, (low, low))
    w = 192
def payload(batch):
    open(marker, "w").write("ran")
    return bytes(batch.data)
try:
    out = forkrun.map(payload, src, workers=w, nodes=1, order="index")
    got = b"".join(bytes(x) for x in out)
    print("OK", len(got))
except RuntimeError as e:
    print("ERR", e)
    sys.exit(0 if "RLIMIT_NOFILE" in str(e) else 3)
"""


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestFdGuardPythonFrontend(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.mkdtemp(prefix="fdguard-py-")
        self.src = os.path.join(self._tmp, "in.txt")
        self.data = b"".join(b"line %04d\n" % i for i in range(200))
        with open(self.src, "wb") as fh:
            fh.write(self.data)
        self.marker = os.path.join(self._tmp, "marker")

    def tearDown(self):
        import shutil
        shutil.rmtree(self._tmp, ignore_errors=True)

    def _run(self, mode):
        code = _PY_DRIVER % {"repo": str(REPO / "python")}
        return subprocess.run(
            [sys.executable, "-c", code, self.src, self.marker, mode],
            capture_output=True, text=True, timeout=60, cwd=str(REPO))

    def test_python_normal_fits(self):
        p = self._run("fits")
        self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
        self.assertIn("OK %d" % len(self.data), p.stdout)
        self.assertTrue(os.path.exists(self.marker))

    def test_python_low_soft_limit_fails_before_payload(self):
        p = self._run("soft")
        self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
        self.assertIn("RLIMIT_NOFILE soft limit", p.stdout)
        self.assertIn("workers=192", p.stdout)
        self.assertFalse(os.path.exists(self.marker),
                         "payload ran despite FD preflight failure")

    def test_python_low_hard_limit_distinguished(self):
        p = self._run("hard")
        self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
        self.assertIn("RLIMIT_NOFILE hard limit", p.stdout)
        self.assertIn("cannot be raised", p.stdout)
        self.assertFalse(os.path.exists(self.marker))


@unittest.skipUnless(_FRUN.exists(), "frun.bash missing")
class TestFdGuardBashFrontend(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.mkdtemp(prefix="fdguard-bash-")
        self.src = os.path.join(self._tmp, "in.txt")
        self.data = b"line 0001\nline 0002\n"
        with open(self.src, "wb") as fh:
            fh.write(self.data)
        self.marker = os.path.join(self._tmp, "marker")

    def tearDown(self):
        import shutil
        shutil.rmtree(self._tmp, ignore_errors=True)

    def _run(self, limit_cmd, workers, payload):
        cmd = (f"{limit_cmd}; . ./frun.bash; "
               f"frun --nodes=1 -j {workers} -k -s {payload} < {self.src}")
        return subprocess.run(["bash", "-c", cmd], cwd=str(REPO),
                              capture_output=True, timeout=60)

    def test_bash_normal_fits(self):
        p = self._run("ulimit -Sn 4096", 4, "cat")
        self.assertEqual(p.returncode, 0, p.stderr.decode()[-1000:])
        self.assertEqual(p.stdout, self.data)

    def test_bash_low_soft_limit_fails_before_workers(self):
        # 192-worker request needs >1024 budgeting 6 fds/worker.
        marker_cmd = f"sh -c 'touch {self.marker}'"
        p = self._run("ulimit -Sn 1024", 192, marker_cmd)
        self.assertNotEqual(p.returncode, 0)
        err = p.stderr.decode()
        self.assertIn("RLIMIT_NOFILE soft limit 1024", err)
        self.assertIn("workers=192", err)
        self.assertIn("refusing to start workers", err)
        self.assertFalse(os.path.exists(self.marker))
        self.assertEqual(p.stdout, b"")

    def test_bash_low_hard_limit_distinguished(self):
        p = self._run("ulimit -Sn 128; ulimit -Hn 128", 192, "cat")
        self.assertNotEqual(p.returncode, 0)
        err = p.stderr.decode()
        self.assertIn("RLIMIT_NOFILE hard limit 128", err)
        self.assertIn("cannot be raised", err)
        self.assertEqual(p.stdout, b"")


if __name__ == "__main__":
    unittest.main()
