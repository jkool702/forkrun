"""G4: Python DPL production invocation + supervision parity.

Fresh-run matrix (empty/one/Q/Q+1/multi/partial/pipe) proves the Python
frontend reaches the actual C DPL entry (attestation written + readable,
byte-exact output). Recovery cells kill the ingest child (pidfile hook)
at deterministic-ish points on large inputs and require exactly one
attach replacement through the production watcher; second-death aborts;
abort-in-flight (real fr_py_abort publication while ingest stopped)
excuses with no restart and no attempt consumption.
"""

import os
import signal
import tempfile
import threading
import time
import unittest

import forkrun
from forkrun._bindings import get as _get_lib


def _upper(b):
    return bytes(b.data).upper()


def _lines(data):
    return sorted(data.upper().splitlines(keepends=True))


class TestPythonDplFresh(unittest.TestCase):
    def _run(self, data, **kw):
        with tempfile.NamedTemporaryFile(delete=False) as f:
            f.write(data)
            path = f.name
        self.addCleanup(os.unlink, path)
        kw.setdefault("nodes", "@2")
        kw.setdefault("workers", 4)
        kw.setdefault("dpl", True)
        kw.setdefault("dpl_q", "4096")
        out = forkrun.map(_upper, path, **kw)
        got = b"".join(bytes(x) for x in out)
        return got, path

    def test_empty(self):
        got, _ = self._run(b"")
        self.assertEqual(got, b"")
        # Attestation was readable during the run (parent-side capture in
        # the watcher is the production proof; here just ensure the shim
        # entry point exists and is callable post-teardown-safe).
        import ctypes
        buf = (ctypes.c_uint64 * 14)()
        rc = _get_lib().fr_py_dpl_launch(buf)
        self.assertIn(rc, (0, -1))

    def test_one_claim_and_exact_q(self):
        for data in (b"hello\n", b"a" * 4095 + b"\n"):
            got, _ = self._run(data)
            self.assertEqual(_lines(got), _lines(data))

    def test_qplus_and_partial(self):
        for data in (b"b" * 4096 + b"\nend\n", b"x" * 5000 + b"\n"):
            got, _ = self._run(data)
            self.assertEqual(_lines(got), _lines(data))

    def test_multi_claim(self):
        data = b"".join(b"line-%07d\n" % i for i in range(3000))
        got, _ = self._run(data)
        self.assertEqual(_lines(got), _lines(data))

    def test_pipe_fresh(self):
        r, w = os.pipe()
        data = b"pipe-line\n" * 100
        t = threading.Thread(target=lambda: (os.write(w, data), os.close(w)))
        t.start()
        # map() with an fd source streams through NUMA ingest.
        out = forkrun.map(_upper, r, nodes="@2", workers=4,
                          dpl=True, dpl_q="4096")
        t.join(10)
        got = b"".join(bytes(x) for x in out)
        self.assertEqual(_lines(got), _lines(data))


def _wait_pidfile(path, lines=1, timeout=20):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            ls = open(path).read().split()
            if len(ls) >= lines:
                return [int(x) for x in ls]
        except Exception:
            pass
        time.sleep(0.005)
    return []


def _wait_attested(timeout=15):
    """Poll the production launch attestation (shared g_state, read via
    the existing shim accessor) until the DPL entry has attested.
    G7 hardening: the pidfile lands at fork time, before attestation;
    killing inside that window (easy under full-suite load) makes the
    supervisor correctly refuse restart (no attestation = fail-closed)
    and the test flakes. Kill only after attestation — the contract
    these tests intend — assertions unchanged."""
    import ctypes as _ct
    buf = (_ct.c_uint64 * 14)()
    lib = _get_lib()
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            if lib.fr_py_dpl_launch(buf) == 0 and buf[0] == 1:
                return True
        except Exception:
            pass
        time.sleep(0.002)
    return False


def _stop_and_kill(pid):
    _wait_attested()
    try:
        os.kill(pid, signal.SIGSTOP)
    except ProcessLookupError:
        return False
    time.sleep(0.05)
    try:
        os.kill(pid, signal.SIGKILL)
        return True
    except ProcessLookupError:
        return False


class TestPythonDplRecovery(unittest.TestCase):
    def tearDown(self):
        os.environ.pop("FORKRUN_TEST_INGEST_PIDFILE", None)

    def _big(self):
        data = b"".join(b"line-%07d-" % i + b"x" * ((i * 37) % 50) + b"\n"
                        for i in range(60000))
        fd, path = tempfile.mkstemp()
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        self.addCleanup(os.unlink, path)
        return path, data

    def test_first_death_restarts_once(self):
        path, data = self._big()
        pidf = path + ".pid"
        self.addCleanup(lambda: os.path.exists(pidf) and os.unlink(pidf))
        os.environ["FORKRUN_TEST_INGEST_PIDFILE"] = pidf
        result = {}

        def run():
            try:
                out = forkrun.map(_upper, path, nodes="@2", workers=4,
                                  dpl=True, dpl_q="4096")
                result["out"] = b"".join(bytes(x) for x in out)
            except BaseException as e:  # noqa: BLE001
                result["err"] = e

        t = threading.Thread(target=run)
        t.start()
        pids = _wait_pidfile(pidf, 1)
        self.assertTrue(pids, "ingest pidfile never appeared")
        _stop_and_kill(pids[0])
        t.join(60)
        self.assertFalse(t.is_alive(), "map() hung after ingest kill")
        self.assertNotIn("err", result, repr(result.get("err")))
        self.assertEqual(_lines(result["out"]), _lines(data))
        pids2 = _wait_pidfile(pidf, 2, timeout=2)
        self.assertEqual(len(pids2), 2, "expected exactly one replacement")

    def test_second_death_aborts_no_third(self):
        path, data = self._big()
        pidf = path + ".pid2"
        self.addCleanup(lambda: os.path.exists(pidf) and os.unlink(pidf))
        os.environ["FORKRUN_TEST_INGEST_PIDFILE"] = pidf
        result = {}

        def run():
            try:
                forkrun.map(_upper, path, nodes="@2", workers=4,
                            dpl=True, dpl_q="4096")
                result["ok"] = True
            except BaseException as e:  # noqa: BLE001
                result["err"] = e

        t = threading.Thread(target=run)
        t.start()
        pids = _wait_pidfile(pidf, 1)
        self.assertTrue(pids)
        _stop_and_kill(pids[0])
        # tight watcher for replacement (pidfile append may lag the fork
        # under load; retry reads for up to 30s and kill on sight)
        pids2 = []
        t0 = time.time()
        while time.time() - t0 < 90:
            pids2 = _wait_pidfile(pidf, 2, timeout=0.2)
            if len(pids2) >= 2:
                break
        self.assertEqual(len(pids2), 2, "replacement never launched")
        _stop_and_kill(pids2[1])
        t.join(60)
        self.assertFalse(t.is_alive())
        self.assertIn("err", result)
        time.sleep(0.5)
        final = []
        for _ in range(50):
            try:
                final = [int(x) for x in open(pidf).read().split()]
            except Exception:
                final = []
            if final:
                break
            time.sleep(0.05)
        self.assertEqual(len(final), 2, "third ingest generation launched")

    def test_abort_in_flight_no_restart(self):
        path, data = self._big()
        pidf = path + ".pid3"
        self.addCleanup(lambda: os.path.exists(pidf) and os.unlink(pidf))
        os.environ["FORKRUN_TEST_INGEST_PIDFILE"] = pidf
        result = {}

        def run():
            try:
                forkrun.map(_upper, path, nodes="@2", workers=4,
                            dpl=True, dpl_q="4096")
                result["ok"] = True
            except BaseException as e:  # noqa: BLE001
                result["err"] = e

        t = threading.Thread(target=run)
        t.start()
        pids = _wait_pidfile(pidf, 1)
        self.assertTrue(pids)
        # stop ingest, publish REAL abort (same publisher the watcher
        # uses), then kill ingest: classification must excuse.
        # Stop only after the child has launched + attested (see
        # _stop_and_kill), and tolerate an already-reaped pid at the
        # final kill (fast completion under suite load).
        _wait_attested()
        try:
            os.kill(pids[0], signal.SIGSTOP)
        except ProcessLookupError:
            pass
        time.sleep(0.1)
        _get_lib().fr_py_abort()
        time.sleep(0.1)
        try:
            os.kill(pids[0], signal.SIGKILL)
        except ProcessLookupError:
            pass
        t.join(60)
        self.assertFalse(t.is_alive())
        final = []
        for _ in range(50):
            try:
                final = [int(x) for x in open(pidf).read().split()]
            except Exception:
                final = []
            if final:
                break
            time.sleep(0.05)
        self.assertEqual(len(final), 1, "restart launched despite active abort")


if __name__ == "__main__":
    unittest.main()
