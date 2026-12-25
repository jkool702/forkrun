"""WO-C3 (audit F-05/F-06): DPL attested-Q parity across frontends.

THE RULE (canonical, engine-owned --
``distributed_pwrite_lazy.c`` qbound clamp):

    effective_q = min(requested_q, FR_MINOR_MASK * min_batch_sz)

with ``min_batch_sz == 1`` when no batch-size config is set (the
configuration every arm below uses). The engine attests the
EFFECTIVE q. Frontends must accept attested == effective exactly --
not merely "some multiple of the mask below the request": a
divisibility check alone would accept a wrong effective value
(e.g. 2*MASK for a 16MiB request) that no frontend should trust.

This test pins the rule at three levels:

1. Static pin: the hard-coded mask literal in each frontend
   (``run.py``, ``frun.bash``, ``forkrun_cleanroom.c``) equals
   ``(1 << FR_MINOR_BITS) - 1`` parsed from ``forkrun_substrate.h``,
   and the engine's canonical clamp expression is present. If
   FR_MINOR_BITS ever changes, this fails instead of the three
   frontends silently drifting from the engine.
2. Python runtime: a real DPL run attests buf[4] == effective_q
   EXACTLY, for both the unclamped (2MiB) and clamped (16MiB ->
   4194303) requests, with byte-exact output.
3. Bash runtime: the ingest report (``FORKRUN_NUMA_INGEST_REPORT``)
   carries "Q": effective_q exactly for both requests (the
   classify trace is written only on the death-handler path, so
   the report is the clean-run observable). NOTE: frun.bash embeds
   engine blobs refreshed by CI/CD; this arm exercises the shipped
   blob's attestation, same caveat as test_dpl_limit_bash.
4. Cleanroom runtime: the launcher's DPL_LAUNCH_V1 evidence line
   carries q= == effective_q exactly for both requests.
"""

import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))
_SUB = REPO / "python" / "forkrun" / "libforkrun_python.so"
_LAUNCHER = REPO / "python" / "forkrun" / "_forkrun_cleanroom"

# FR_MINOR_BITS from forkrun_substrate.h (protected header, read-only).
_hdr = (REPO / "forkrun_substrate.h").read_text()
_m = re.search(r"#define FR_MINOR_BITS (\d+)", _hdr)
FR_MINOR_BITS = int(_m.group(1)) if _m else 22
FR_MINOR_MASK = (1 << FR_MINOR_BITS) - 1
QBOUND = FR_MINOR_MASK * 1  # min_batch_sz == 1 in these tests
NORMAL_Q = 2097152     # 2MiB < qbound: effective == requested
OVERSIZE_Q = 16777216  # 16MiB > qbound: effective == qbound


class TestMaskLiteralPin(unittest.TestCase):
    """F-05 static pin: frontend literals track the engine header."""

    def test_engine_canonical_clamp_present(self):
        dpl = (REPO / "distributed_pwrite_lazy.c").read_text()
        self.assertIn("FR_MINOR_MASK * min_batch_sz", dpl)

    def test_frontend_literals_match_header(self):
        for rel in ("python/forkrun/run.py", "frun.bash",
                    "forkrun_cleanroom.c"):
            text = (REPO / rel).read_text()
            self.assertIn(
                str(FR_MINOR_MASK), text,
                "%s does not contain the FR_MINOR_MASK literal %d "
                "(drifted from forkrun_substrate.h FR_MINOR_BITS=%d?)"
                % (rel, FR_MINOR_MASK, FR_MINOR_BITS))


@unittest.skipUnless(_SUB.exists(), "substrate not built")
class TestPythonExactQ(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.mkdtemp(prefix="dpl-qparity-py-")
        self.src = os.path.join(self._tmp, "in.bin")
        self.data = b"".join(b"line %06d\n" % i for i in range(20000))
        with open(self.src, "wb") as fh:
            fh.write(self.data)

    def _attested_q(self, requested_q):
        """Run one DPL map; poll the launch attestation; return buf[4]."""
        import ctypes
        import forkrun
        from forkrun._bindings import get as _get_lib
        lib = _get_lib()
        result = {}

        def run():
            try:
                out = forkrun.map(lambda b: b.data, self.src,
                                  nodes="@2", workers=4, order="index",
                                  dpl=True, dpl_q=str(requested_q))
                result["out"] = b"".join(bytes(x) for x in out)
            except BaseException as e:  # noqa: BLE001
                result["err"] = e

        t = threading.Thread(target=run)
        t.start()
        expected = min(requested_q, QBOUND)
        buf = (ctypes.c_uint64 * 14)()
        got = None
        t0 = time.time()
        while time.time() - t0 < 20:
            try:
                if lib.fr_py_dpl_launch(buf) == 0 and buf[0] == 1 \
                        and int(buf[4]) == expected:
                    got = int(buf[4])
                    break
            except Exception:
                pass
            if not t.is_alive():
                break
            time.sleep(0.002)
        t.join(30)
        self.assertFalse(t.is_alive(), "map() hung")
        self.assertNotIn("err", result, repr(result.get("err")))
        self.assertEqual(result.get("out"), self.data)
        return got, expected

    def test_unclamped_q_attests_exactly(self):
        got, expected = self._attested_q(NORMAL_Q)
        self.assertEqual(got, expected)

    def test_clamped_q_attests_exactly_the_bound(self):
        got, expected = self._attested_q(OVERSIZE_Q)
        self.assertEqual(got, expected)
        self.assertEqual(got, QBOUND)


class TestBashExactQ(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.mkdtemp(prefix="dpl-qparity-bash-")
        self.src = os.path.join(self._tmp, "in.txt")
        with open(self.src, "w") as fh:
            fh.write("".join("%d\n" % i for i in range(1, 5001)))
        self.report = os.path.join(self._tmp, "report.json")

    def _run(self, claim):
        env = dict(os.environ)
        env["FORKRUN_NUMA_INGEST"] = "distributed-pwrite-lazy"
        env["FORKRUN_NUMA_INGEST_CLAIM"] = str(claim)
        env["FORKRUN_NUMA_INGEST_REPORT"] = self.report
        cmd = (". ./frun.bash; frun --nodes=@2 -k printf '%s\\n' < "
               + self.src)
        proc = subprocess.Popen(
            ["bash", "-c", cmd], cwd=str(REPO), env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, start_new_session=True)
        try:
            out, err = proc.communicate(timeout=90)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, 9)
            proc.communicate()
            self.fail("Bash DPL run timed out (claim=%d)" % claim)
        self.assertEqual(proc.returncode, 0, "stderr tail: %s" % err[-2000:])
        self.assertEqual(out.splitlines(),
                         [str(i) for i in range(1, 5001)])
        self.assertTrue(os.path.exists(self.report),
                        "no ingest report written")
        text = Path(self.report).read_text()
        m = re.search(r'"Q":(\d+)', text)
        self.assertIsNotNone(m, "no Q in ingest report: %r" % text[:500])
        return int(m.group(1))

    def test_unclamped_q_attests_exactly(self):
        self.assertEqual(self._run(NORMAL_Q), NORMAL_Q)

    def test_clamped_q_attests_exactly_the_bound(self):
        self.assertEqual(self._run(OVERSIZE_Q), QBOUND)


_PLUGIN_C = r'''
#include "forkrun_plugin.h"
#include <stdio.h>
int forkrun_use_ctx = FORKRUN_CTX_ENABLE|FORKRUN_CTX_FLAG_RAW;
int copyq(int argc, char **argv, const struct forkrun_ctx *ctx){
  (void)argc; (void)argv;
  uint64_t n = ctx->batch_byte_length;
  const char *in = (const char*)(uintptr_t)ctx->reserved[0];
  if (in == NULL) return -1;
  if (n && fwrite(in, 1, (size_t)n, stdout) != (size_t)n) return -2;
  return fflush(stdout) == 0 ? 0 : -2;
}
'''


@unittest.skipUnless(_LAUNCHER.exists() and _SUB.exists(),
                     "cleanroom launcher / substrate not built")
class TestCleanroomExactQ(unittest.TestCase):
    def setUp(self):
        # Identity map 0,1 needs >=2 physical nodes online (same
        # constraint as test_cleanroom_numa's DPL arm).
        try:
            online = open("/sys/devices/system/node/online").read().strip()
            nnodes = sum((int(p.split("-")[1]) - int(p.split("-")[0]) + 1)
                         if "-" in p else 1 for p in online.split(","))
        except Exception:
            nnodes = 0
        if nnodes < 2:
            self.skipTest("cleanroom DPL identity map needs >=2 "
                          "physical nodes (online=%r)" % (online,))
        self._tmp = tempfile.mkdtemp(prefix="dpl-qparity-cr-")
        src_c = os.path.join(self._tmp, "copyq.c")
        with open(src_c, "w") as fh:
            fh.write(_PLUGIN_C)
        self.plugin = os.path.join(self._tmp, "copyq.so")
        subprocess.run(
            ["gcc", "-shared", "-fPIC", "-O2",
             "-I", str(REPO / "ring_loadables"), "-o", self.plugin, src_c],
            check=True, capture_output=True, text=True)
        self.corpus = os.path.join(self._tmp, "in.txt")
        with open(self.corpus, "w") as fh:
            fh.write("".join("line %06d\n" % i for i in range(512)))
        self.result = os.path.join(self._tmp, "out.bin")

    def _run(self, claim):
        src_fd = os.open(self.corpus, os.O_RDONLY)
        out_fd = os.open(self.result, os.O_RDWR | os.O_CREAT | os.O_TRUNC,
                         0o600)
        argv = [
            str(_LAUNCHER), "--so", str(_SUB),
            "--workers", "4", "--lines", "64", "--bytes", "0",
            "--on-error", "0", "--retry", "3",
            "--src", str(src_fd), "--result", str(out_fd),
            "--stats-fd", "-1",
            "--plugin", self.plugin, "--func", "copyq",
            "--nodes", "2", "--numa-map", "0,1",
            "--order", "index", "--dpl-q", str(claim),
        ]
        try:
            proc = subprocess.Popen(
                argv, pass_fds=(src_fd, out_fd),
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                text=True)
        finally:
            os.close(src_fd)
            os.close(out_fd)
        try:
            _out, err = proc.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            self.fail("cleanroom DPL run timed out (claim=%d)" % claim)
        self.assertEqual(proc.returncode, 0, "stderr tail: %s" % err[-2000:])
        m = re.search(r"DPL_LAUNCH_V1 .*?\bq=(\d+)\b", err)
        self.assertIsNotNone(
            m, "no DPL_LAUNCH_V1 q= in launcher stderr: %r"
            % [l for l in err.splitlines() if "DPL" in l][:5])
        return int(m.group(1))

    def test_unclamped_q_attests_exactly(self):
        self.assertEqual(self._run(NORMAL_Q), NORMAL_Q)

    def test_clamped_q_attests_exactly_the_bound(self):
        self.assertEqual(self._run(OVERSIZE_Q), QBOUND)


if __name__ == "__main__":
    unittest.main()
