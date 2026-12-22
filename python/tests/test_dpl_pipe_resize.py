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


if __name__ == "__main__":
    unittest.main()
