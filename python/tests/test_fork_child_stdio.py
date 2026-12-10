"""fork_child must give the child fresh stdio buffers (G7A).

Measured failure: in a threaded host process (the full unittest suite),
a worker forked from a thread while another thread held the inherited
buffered-stdout lock deadlocked forever on its first _flush()
(_io__Buffered_flush -> PyThread_acquire_lock), wedging the reactor,
the _RUN_LOCK, and every later test. The child now replaces
sys.stdout/sys.stderr with fresh wrappers on the same fds (1/2) inside
fork_child — the single fork primitive — so no inherited lock state
can deadlock it, and the parent's pending buffered output is not
duplicated by the child.
"""

import os
import sys
import unittest

from forkrun import _childreg


class TestForkChildStdio(unittest.TestCase):
    def test_child_gets_fresh_stdout_on_same_fd(self):
        parent_stdout_id = id(sys.stdout)
        r, w = os.pipe()
        pid = _childreg.fork_child('test-stdio')
        if pid == 0:
            # Child: point fd 1 at the pipe (the fresh wrapper wraps
            # fd 1, so writes still land there), report identity, flush.
            os.dup2(w, 1)
            os.close(r)
            os.close(w)
            sys.stdout.write(
                f"CHILD_STDOUT_NEW={id(sys.stdout) != parent_stdout_id}\n")
            sys.stdout.flush()
            os._exit(0)
        os.close(w)
        data = b""
        while True:
            chunk = os.read(r, 4096)
            if not chunk:
                break
            data += chunk
        os.close(r)
        _, status = os.waitpid(pid, 0)
        self.assertTrue(os.WIFEXITED(status), data)
        self.assertEqual(os.WEXITSTATUS(status), 0, data)
        self.assertIn(b"CHILD_STDOUT_NEW=True", data)
        # Parent stdio untouched.
        self.assertEqual(id(sys.stdout), parent_stdout_id)
        sys.stdout.write("")  # still usable


if __name__ == "__main__":
    unittest.main()
