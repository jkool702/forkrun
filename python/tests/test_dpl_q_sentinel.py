"""Dry-run regression catches (post-R5 i9 rerun):

1. dpl_q='' is the established "engine default" sentinel (harness
   drivers transport it for every non-DPL cell). R5-11 validation
   rejected it -> 198 pylocked rows failed in one sweep. '' must
   canonicalize to None, never raise.
2. Oversize Q follows PRODUCTION parity: ring_numa_ingest_main
   clamps chunk_size to FR_MINOR_MASK*min_batch_sz. DPL originally
   failed closed (R5-15), breaking planned qsweep cells at Q=4MiB
   and 16MiB. DPL now clamps identically; attestation shows the
   clamped Q and frontends accept the clamp boundary.
"""

import os
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))
_SUB = REPO / "python" / "forkrun" / "libforkrun_python.so"


def _echo(b):
    return b.data


@unittest.skipUnless(_SUB.exists(), "substrate not built")
class TestDplQSENTINEL(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-q-")
        cls.src = os.path.join(cls._tmp, "in.bin")
        cls.data = b"".join(b"line %06d\n" % i for i in range(20000))
        with open(cls.src, "wb") as fh:
            fh.write(cls.data)

    def _map(self, **kw):
        import forkrun
        out = forkrun.map(_echo, self.src, nodes="@2", workers=2,
                          order="index", **kw)
        return b"".join(bytes(x) for x in out)

    def test_empty_string_q_means_default_non_dpl(self):
        # The harness-driver shape: legacy NUMA, dpl_q='' transported.
        self.assertEqual(self._map(dpl=False, dpl_q=""), self.data)

    def test_empty_string_q_means_default_dpl(self):
        self.assertEqual(self._map(dpl=True, dpl_q=""), self.data)

    def test_oversize_q_clamps_and_stays_exact(self):
        # 4MiB and 16MiB exceed FR_MINOR_MASK*1: clamp parity, exact out.
        for q in ("4194304", "16777216"):
            self.assertEqual(self._map(dpl=True, dpl_q=q), self.data)


if __name__ == "__main__":
    unittest.main()
