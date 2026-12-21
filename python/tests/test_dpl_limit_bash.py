"""R5-02 regression: DPL honours Bash -n (exactly-N, clean termination).

The -n limit is a Bash-frontend feature (the Python run() API exposes
no limit parameter), so these tests drive the shipped frun.bash with
FORKRUN_NUMA_INGEST=distributed-pwrite-lazy. Pre-fix behaviour:
  * pipe arm: permanent hang (executors looped fill->discard past the
    cutoff on an infinite producer; tails frozen, admission parked).
  * file arm: accounting race at the cutoff (join counted
    committed-but-unpublished claims past a mid-flight cutoff).

Assertions are the behavioural EOF-frontier contract: the run
TERMINATES cleanly (exit 0 before the timeout -- that is the sentinel
being published and frontends validating it) with EXACTLY the first
100 lines, ordered, no more and no fewer. The G2 crash suite covers
the frontier sentinel's internal consistency separately.

NOTE: frun.bash selects shipped embedded blobs by CPU tier. These
tests therefore exercise whatever blobs are committed in frun.bash;
CI's blob-refresh PR keeps them in sync with the C sources (this is
the same caveat as every other Bash-frontend test in this repo).
"""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
FRUN = REPO / "frun.bash"
sys.path.insert(0, str(REPO / "python"))

_TIMEOUT = 90


def _run_dpl_limit(cmd):
    """cmd: full bash -c payload (frun invocation). Returns (rc, lines)."""
    env = dict(os.environ)
    env["FORKRUN_NUMA_INGEST"] = "distributed-pwrite-lazy"
    proc = subprocess.Popen(
        ["bash", "-c", cmd], cwd=str(REPO), env=env,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, start_new_session=True)
    try:
        out, err = proc.communicate(timeout=_TIMEOUT)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, 9)
        proc.communicate()
        raise AssertionError(
            "DPL -n run did not terminate within %ds (the R5-02 hang): %s"
            % (_TIMEOUT, cmd))
    return proc.returncode, out.splitlines(), err


class TestDplLimitBash(unittest.TestCase):
    def setUp(self):
        if not FRUN.exists():
            self.skipTest("frun.bash not present")
        self._tmp = tempfile.mkdtemp(prefix="dpl-limit-")
        self.src = os.path.join(self._tmp, "in.txt")
        with open(self.src, "w") as fh:
            fh.write("".join("%d\n" % i for i in range(1, 5001)))

    def test_file_limit_exact_100(self):
        rc, lines, err = _run_dpl_limit(
            ". ./frun.bash; frun --nodes=@2 -k -n 100 printf '%s\\n' < "
            + self.src)
        self.assertEqual(rc, 0, "stderr tail: %s" % err[-2000:])
        self.assertEqual(lines, [str(i) for i in range(1, 101)])

    def test_infinite_pipe_limit_exact_100(self):
        # `yes` never EOFs: termination can only come from the limit
        # path (cutoff observed mid-fill, admission stopped, sentinel
        # published). This is the arm that hung permanently pre-fix.
        rc, lines, err = _run_dpl_limit(
            ". ./frun.bash; yes | frun --nodes=@2 -k -n 100 printf '%s\\n'")
        self.assertEqual(rc, 0, "stderr tail: %s" % err[-2000:])
        self.assertEqual(lines, ["y"] * 100)


if __name__ == "__main__":
    unittest.main()
