"""Rental-prep zero-copy DPL ingest variant.

Regular-file chunks transfer via copy_file_range (fallback ladder:
double-splice via per-executor pipe, then pread/pwrite) instead of
read-into-staging + pwrite, with parallel offset-explicit reads
(no input_turn serialization).  Pipes keep the serialized read
path.  Opt-in via `dpl_zero_copy=True` (Python) / the
`zero-copy-v1` token; orthogonal to placement (blind + zero-copy
is valid).  Attestation: report `transfer` field +
`zc_fallbacks` counter make the rung actually used observable.

These tests pin byte-exactness across the chunk-boundary matrix
(empty / sub-chunk / exact-Q / partial-final / multi-chunk),
the pipe fallback, blind+ZC composition, and loud validation.
"""

import json
import os
import sys
import tempfile
import threading
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))

_SUBSTRATE = REPO / "python" / "forkrun" / "libforkrun_python.so"
_Q = "65536"  # small Q forces many chunks on a small file


def _echo(b):
    return b.data


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplZeroCopy(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-zc-")
        cls._report = os.path.join(cls._tmp, "report.json")

    def _write(self, name, data):
        p = os.path.join(self._tmp, name)
        with open(p, "wb") as fh:
            fh.write(data)
        return p

    def _map(self, path, **kw):
        import forkrun
        os.environ["FORKRUN_NUMA_INGEST_REPORT"] = self._report
        try:
            out = forkrun.map(_echo, path, nodes="@4", workers=4,
                              order="index", dpl=True, dpl_q=_Q, **kw)
        finally:
            os.environ.pop("FORKRUN_NUMA_INGEST_REPORT", None)
        return b"".join(bytes(x) for x in out)

    def _report_json(self):
        with open(self._report) as fh:
            return json.load(fh)

    def test_exactness_matrix(self):
        cases = {
            "empty": b"",
            "subchunk": b"hello zero copy\n",
            "exact_q": b"x" * int(_Q),
            "q_plus_partial": b"y" * (int(_Q) + 12345),
            "multi_chunk": b"".join(b"line %06d\n" % i
                                     for i in range(30000)),
        }
        for label, data in cases.items():
            with self.subTest(case=label):
                path = self._write(label + ".bin", data)
                got = self._map(path, dpl_zero_copy=True)
                self.assertEqual(got, data)

    def test_report_attests_transfer(self):
        data = b"z" * (3 * int(_Q) + 7)
        path = self._write("rep.bin", data)
        self.assertEqual(self._map(path, dpl_zero_copy=True), data)
        rep = self._report_json()
        self.assertTrue(rep.get("zero_copy"))
        # tmpfs -> memfd copy_file_range returns EXDEV (cross-mount)
        # on this kernel, so the double-splice rung serves file
        # chunks; on filesystems where CFR works it serves instead.
        # Either is attested zero-copy -- read_pwrite is not.
        # R5-17.7: a rung that served a prefix chunk whose tail fell
        # back to read+pwrite is classified "+read(mixed)", never as
        # the pure rung -- accept those buckets too.
        self.assertIn(rep.get("transfer"),
                      ("copy_file_range", "splice", "mixed",
                       "copy_file_range+read(mixed)",
                       "splice+read(mixed)", "mixed+read(mixed)"))
        self.assertGreater(
            rep.get("zc_cfr_chunks", 0) + rep.get("zc_splice_chunks", 0), 0)
        self.assertIn("zc_fallbacks", rep)

    def test_blind_plus_zero_copy(self):
        data = b"q" * (2 * int(_Q) + 99)
        path = self._write("blindzc.bin", data)
        got = self._map(path, dpl_zero_copy=True, dpl_numa_blind=True)
        self.assertEqual(got, data)
        rep = self._report_json()
        self.assertEqual(rep.get("placement_mode"), "numa-blind")
        self.assertTrue(rep.get("zero_copy"))

    def test_pipe_uses_splice_path_and_stays_exact(self):
        # Pipe input: serialized-by-construction double-splice
        # (turn-held), never simultaneous multi-process splice.
        # Fallback to read_pwrite is acceptable only if splice is
        # refused by the kernel (zc_fallbacks would then be > 0)."
        data = b"".join(b"line %06d\n" % i for i in range(20000))
        rfd, wfd = os.pipe()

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
            got = self._map(rfd, dpl_zero_copy=True)
        finally:
            th.join(timeout=30)
            os.close(rfd)
        self.assertEqual(got, data)
        rep = self._report_json()
        self.assertTrue(rep.get("zero_copy"))
        # Splice rung must have served on this Linux host; a kernel
        # refusing splice would show read_pwrite + fallbacks instead.
        self.assertEqual(rep.get("transfer"), "splice")
        self.assertGreater(rep.get("zc_pipe_chunks", 0), 0)

    def test_inherited_offset_honored(self):
        # INVARIANTS §16/§20 (F-PY-UMA1): the coordinate base is
        # byte 0 ALWAYS, enforced by reset -- never by querying
        # SEEK_CUR (query-then-trust dropped [0,K) heads 32 times).
        # A caller-positioned fd is rewound at DPL entry; the full
        # stream from byte 0 is ingested regardless of entry cursor.
        import forkrun
        data = b"".join(b"line%08d\n" % i for i in range(50000))
        path = self._write("offset.bin", data)
        fd = os.open(path, os.O_RDONLY)
        try:
            os.lseek(fd, 13, os.SEEK_SET)   # dirty cursor mid-stream
            os.environ["FORKRUN_NUMA_INGEST_REPORT"] = self._report
            try:
                out = forkrun.map(_echo, fd, nodes="@4", workers=4,
                                  order="index", dpl=True, dpl_q=_Q,
                                  dpl_zero_copy=True)
                got = b"".join(bytes(x) for x in out)
            finally:
                os.environ.pop("FORKRUN_NUMA_INGEST_REPORT", None)
        finally:
            os.close(fd)
        self.assertEqual(got, data)   # byte 0 base, cursor irrelevant

    def test_zero_copy_requires_dpl(self):
        import forkrun
        path = self._write("v.bin", b"abc\n")
        with self.assertRaises(ValueError):
            forkrun.map(_echo, path, nodes="@4", workers=4,
                        dpl_zero_copy=True)


if __name__ == "__main__":
    unittest.main()
