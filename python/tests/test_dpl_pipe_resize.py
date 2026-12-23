"""DPL entry resizes a FIFO input pipe to 1MiB (legacy-ingest parity).

Legacy ingest has always attempted F_SETPIPE_SZ(1MiB) on FIFO infd;
DPL missed it, so Bash pipeline (`cat file | frun` DPL) cells ran
through a default 64KiB pipe in the pipe-input baseline. The resize
must happen at DPL entry and be observable on the caller's fd after
the run (the fd is shared; frontend does not close caller fds).
"""

import fcntl
import os
import sys
import threading
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))
_SUB = REPO / "python" / "forkrun" / "libforkrun_python.so"


def _echo(b):
    return b.data


@unittest.skipUnless(_SUB.exists(), "substrate not built")
class TestDplPipeResize(unittest.TestCase):
    def test_dpl_entry_resizes_input_pipe_to_1mib(self):
        import forkrun
        data = b"".join(b"line %06d\n" % i for i in range(50000))
        rfd, wfd = os.pipe()
        # Start from the minimum so any growth is attributable to DPL.
        try:
            fcntl.fcntl(wfd, fcntl.F_SETPIPE_SZ, 4096)
        except OSError:
            pass
        self.assertEqual(fcntl.fcntl(wfd, fcntl.F_GETPIPE_SZ), 4096)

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
            out = forkrun.map(_echo, rfd, nodes="@2", workers=2,
                              order="index", dpl=True, dpl_q="65536")
            got = b"".join(bytes(x) for x in out)
        finally:
            th.join(timeout=30)
            os.close(rfd)
        self.assertEqual(got, data)
        # Resize is observable on the (still-open) write end's pipe:
        # capacity is a property of the pipe, readable from either end
        # -- but we closed wfd in feed(); reopen check via a fresh pipe
        # is meaningless, so assert via the read end BEFORE close in a
        # second pass if needed. Here: rfd was closed above; instead
        # verify indirectly -- a second run keeping rfd open:
        rfd, wfd = os.pipe()
        try:
            fcntl.fcntl(wfd, fcntl.F_SETPIPE_SZ, 4096)
        except OSError:
            pass
        th = threading.Thread(target=lambda: (os.write(wfd, data), os.close(wfd)))
        th.start()
        try:
            out = forkrun.map(_echo, rfd, nodes="@2", workers=2,
                              order="index", dpl=True, dpl_q="65536")
            b"".join(bytes(x) for x in out)
            size_after = fcntl.fcntl(rfd, fcntl.F_GETPIPE_SZ)
        finally:
            th.join(timeout=30)
            os.close(rfd)
        self.assertEqual(size_after, 1048576)


class TestDplPipeWindow(unittest.TestCase):
    """Unknown-size streams recycle claim slots in a 4096-entry window
    instead of hitting the old M0A 2TiB hard cap (1<<20 claims).

    8192 claims at Q=4096 must flow through the window exact, in both
    plain DPL (read_claim) and ZC (double-splice primary) shapes."""

    def _pipe_map(self, data, **kw):
        import forkrun
        rfd, wfd = os.pipe()
        def feed():
            try:
                mv = memoryview(data)
                while mv:
                    n = os.write(wfd, mv[:65536]); mv = mv[n:]
            finally:
                os.close(wfd)
        th = threading.Thread(target=feed); th.start()
        try:
            out = forkrun.map(_echo, rfd, nodes="@2", workers=2,
                              order="index", dpl=True, dpl_q="4096", **kw)
            return b"".join(bytes(x) for x in out)
        finally:
            th.join(timeout=60); os.close(rfd)

    def test_eight_thousand_claims_pipe_exact(self):
        data = b"".join(b"line %06d\n" % i for i in range(2500000))
        self.assertGreater(len(data) // 4096, 4096)  # > window claims
        self.assertEqual(self._pipe_map(data), data)
        self.assertEqual(self._pipe_map(data, dpl_zero_copy=True), data)


class TestDplPipeWindowSeam(unittest.TestCase):
    """Wraparound correctness under FR_DIST_TEST_WINDOW=8: hundreds of
    slot reuses (100+ wraps) through plain DPL and ZC pipe paths,
    including a slow-payload stall against the window bound. The
    publisher-clear invariant (done=0 between publish and next
    commit) is what these exactness checks exercise: a stale
    claim_done read would republish a previous occupant's range
    and corrupt output loudly here."""

    def _pipe_map(self, data, payload=None, **kw):
        import forkrun
        old = os.environ.get("FR_DIST_TEST_WINDOW")
        os.environ["FR_DIST_TEST_WINDOW"] = "8"
        rfd, wfd = os.pipe()
        def feed():
            try:
                mv = memoryview(data)
                while mv:
                    n = os.write(wfd, mv[:65536]); mv = mv[n:]
            finally:
                os.close(wfd)
        th = threading.Thread(target=feed); th.start()
        try:
            out = forkrun.map(payload or _echo, rfd, nodes="@2", workers=2,
                              order="index", dpl=True, dpl_q="4096", **kw)
            return b"".join(bytes(x) for x in out)
        finally:
            th.join(timeout=60); os.close(rfd)
            if old is None:
                os.environ.pop("FR_DIST_TEST_WINDOW", None)
            else:
                os.environ["FR_DIST_TEST_WINDOW"] = old

    def test_wraparound_plain_and_zc_pipe_exact(self):
        data = b"".join(b"line %06d\n" % i for i in range(250000))
        self.assertGreater(len(data) // 4096, 8 * 50)  # >50 wraps
        self.assertEqual(self._pipe_map(data), data)
        self.assertEqual(self._pipe_map(data, dpl_zero_copy=True), data)

    def test_wraparound_stalled_executor_exact(self):
        import time as _time
        def slow(b):
            _time.sleep(0.002)
            return bytes(b.data).upper()
        data = b"".join(b"line %06d\n" % i for i in range(100000))
        self.assertEqual(self._pipe_map(data, payload=slow), data.upper())


if __name__ == "__main__":
    unittest.main()
