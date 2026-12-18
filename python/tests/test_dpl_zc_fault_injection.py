"""test_dpl_zc_fault_injection.py -- DZC second-leg splice fault injection.

External review R1-F1/F2 (2026-12-18): the zero-copy fallback paths
after a pipe->memfd splice failure could (a) lose bytes already
spliced out of a pipe source, and (b) leave residue in the
per-executor pipe that the next chunk would splice at the wrong
offset. Both fixes (recover-from-pipe for pipe input, drain-then-
pread for file input) need a deterministic fault to exercise them:
LD_PRELOAD interposition fails every Nth second-leg splice with
EINVAL (plugins/zc_fault_splice.c).

Doubles as the mutation check: with the fixes reverted, the every=1
arms must fail byte-exactness (skipped/duplicated bytes).
"""
import ctypes
import json
import os
import subprocess
import sys
import tempfile
import unittest

_HERE = os.path.dirname(os.path.abspath(__file__))
_ROOT = os.path.normpath(os.path.join(_HERE, os.pardir, os.pardir))
for _p in (os.path.join(_ROOT, "python"), _HERE):
    if _p not in sys.path:
        sys.path.insert(0, _p)

FAULT_SRC = os.path.join(_HERE, "plugins", "zc_fault_splice.c")
DATA = b"".join(b"line%08d\n" % i for i in range(200000))  # 2.8 MB


def _build_fault(tmp):
    so = os.path.join(tmp, "zc_fault_splice.so")
    subprocess.run(["gcc", "-O2", "-shared", "-fPIC", "-o", so, FAULT_SRC,
                    "-ldl"], check=True, capture_output=True)
    return so


class TestZcSecondLegFaults(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="zc-fault-")
        cls.so = _build_fault(cls._tmp)
        cls.src = os.path.join(cls._tmp, "in.bin")
        with open(cls.src, "wb") as f:
            f.write(DATA)
        cls.rep = os.path.join(cls._tmp, "rep.json")

    def _run_child(self, body, every):
        env = dict(os.environ)
        env["LD_PRELOAD"] = self.so
        env["ZC_FAULT_SPLICE_EVERY"] = str(every)
        env["FORKRUN_NUMA_INGEST_REPORT"] = self.rep
        env["PYTHONPATH"] = os.path.join(_ROOT, "python")
        out = os.path.join(self._tmp, "out.bin")
        code = body % {"src": self.src, "out": out}
        p = subprocess.run([sys.executable, "-c", code], env=env,
                           capture_output=True, text=True, timeout=300)
        self.assertEqual(p.returncode, 0, p.stderr[-2000:])
        return open(out, "rb").read()

    def test_file_zc_second_leg_failures_exact(self):
        # File input: Q small -> many chunks; every=1 faults EVERY
        # second-leg splice, so rung 2 always falls back -- and the
        # drain must keep chunk N+1 clean.
        body = (
            "import forkrun\n"
            "out = forkrun.map(lambda b: bytes(b.data), '%(src)s',"
            " workers=4, nodes='@4', order='index', dpl=True,"
            " dpl_q='65536', dpl_zero_copy=True)\n"
            "open('%(out)s','wb').write(b''.join(bytes(x) for x in out))\n")
        for every in (1, 2, 3):
            got = self._run_child(body, every)
            self.assertEqual(got, DATA, f"every={every}: file ZC corrupted")
            rep = json.load(open(self.rep))
            self.assertGreater(rep["zc_fallbacks"], 0,
                               f"every={every}: fault never fired")

    def test_pipe_zc_second_leg_failures_exact(self):
        # Pipe input: bytes spliced out of the source pipe must be
        # RECOVERED from the private pipe, never skipped.
        body = (
            "import os, subprocess, sys\n"
            "r, w = os.pipe()\n"
            "feed = subprocess.Popen([sys.executable, '-c',\n"
            "  'import sys; sys.stdout.buffer.write(open(sys.argv[1],chr(114)+chr(98)).read())',\n"
            f"  '{self.src}'], stdout=w)\n"
            "os.close(w)\n"
            "import forkrun\n"
            "chunks = forkrun.stream(lambda b: bytes(b.data), r,"
            " workers=4, nodes='@4', dpl=True, dpl_q='65536',"
            " dpl_zero_copy=True, order='none')\n"
            "got = b''.join(bytes(x) for x in chunks)\n"
            "feed.wait()\n"
            "open('%(out)s','wb').write(got)\n")
        # stream is unordered here; compare line multisets
        expect = sorted(DATA.split(b"\n"))
        for every in (1, 2):
            got = self._run_child(body, every)
            self.assertEqual(sorted(got.split(b"\n")), expect,
                             f"every={every}: pipe ZC lost/duplicated bytes")


if __name__ == "__main__":
    unittest.main()
