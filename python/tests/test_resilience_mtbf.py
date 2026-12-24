"""Throughput vs injected-failure count on a ~10s baseline stream.

Design (owner-directed): size the input for a ~10 s clean baseline
at measured rate, then inject exactly 1 / 10 / 100 worker kills
(segment-gated: each failure lands in a distinct stream segment,
so respawned generations replay the killed batch without
re-killing it -- per-segment kill files, not per-pid, which is
what keeps this an economics measurement rather than a
poison-pill/retry-limit exercise).

Recovery is a fixed per-kill cost (~10-100 ms supervisor episode),
so the throughput tax must shrink as failures get rarer relative
to run length -- and at 100 failures the interesting question is
whether the tax stays bounded at all. A ProcessPool baseline on
the SAME input (fork context, prep inside the timer, as in
test_resilience_headline) anchors the comparison: the pool has
no recovery capability whatsoever.

Fixture: /dev/shm/g8-bench-inputs/W1-large.bin truncated to the
first ~3.6 GiB (measured ~360 MB/s stream rate -> ~10 s baseline);
skips cleanly where the fixture is absent (stock CI).
"""

import glob
import hashlib
import os
import shutil
import statistics
import sys
import tempfile
import time
import unittest
from multiprocessing import get_context

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import forkrun  # noqa: E402
import importlib as _il
_run_mod = _il.import_module("forkrun.run")  # submodule, not __init__'s run() fn
from forkrun._bindings import find_substrate  # noqa: E402

from _helpers import ChildLifecycleMixin, assert_no_zombies  # noqa: E402

try:
    _HAVE_LIB = find_substrate() is not None
except Exception:
    _HAVE_LIB = False

_FIXTURE = "/dev/shm/g8-bench-inputs/W1-large.bin"
_BYTES = 3865470566  # ~3.6 GiB: ~10 s at measured ~360 MB/s stream rate
_FAILURES = [1, 10, 100]
_WORKERS = 16


def _upper(chunk):
    return chunk.upper()


def _write_payload(kdir, seg_size, limit, modname):
    mod = os.path.join(kdir, modname + ".py")
    with open(mod, "w") as fh:
        fh.write(
            "import glob, os, signal, time\n"
            "KDIR = %r\n"
            "SEG = %d\n"
            "LIMIT = %d\n"
            "def payload(batch):\n"
            "    if LIMIT and SEG:\n"
            "        seg = batch.byte_offset // SEG\n"
            "        mine = os.path.join(KDIR, 's-%%d' %% seg)\n"
            "        if not os.path.exists(mine):\n"
            "            kf = glob.glob(os.path.join(KDIR, 's-*'))\n"
            "            if len(kf) < LIMIT:\n"
            "                with open(mine, 'w') as _m:\n"
            "                    _m.write(repr(time.monotonic()))\n"
            "                os.kill(os.getpid(), signal.SIGKILL)\n"
            "    return bytes(batch.data).upper()\n"
            % (kdir, seg_size, limit))
    return modname + ":payload"


@unittest.skipUnless(_HAVE_LIB, "substrate .so not built")
@unittest.skipUnless(os.path.exists(_FIXTURE), "W1-large fixture absent")
class TestResilienceMTBF(ChildLifecycleMixin, unittest.TestCase):
    def setUp(self):
        # The production respawn cap (3/slot) is a safety bound against
        # kill loops; 100 distributed kills would trip it by design.
        # This test measures recovery economics, so lift it here --
        # cap behaviour itself is covered by reactor unit tests.
        self._old_cap = _run_mod.REACTOR_RESPAWN_CAP
        _run_mod.REACTOR_RESPAWN_CAP = -1

    def tearDown(self):
        _run_mod.REACTOR_RESPAWN_CAP = self._old_cap
        assert_no_zombies(self)

    def _stream_hash(self, spec, path):
        # CRC32, not SHA-256: this box's hashlib sha256 runs at
        # ~300 MB/s and would throttle the timed consumer instead of
        # forkrun. CRC32 (zlib, ~25 GB/s) keeps verification honest
        # without becoming the bottleneck.
        import zlib as _zlib
        v = 0
        t0 = time.monotonic()
        for rec in forkrun.stream(spec, path, nodes=1, workers=_WORKERS,
                                  orchestrator=True, order="index"):
            v = _zlib.crc32(bytes(rec), v)
        return v, time.monotonic() - t0

    @staticmethod
    def _median3(fn):
        """Median wall of 3 runs: single-rep stream/map baselines vary
        855-1597 MB/s on this box (thermal + quantum bimodality);
        kill-tax ratios computed off a lucky/unlucky single rep are
        meaningless. Kill scenarios stay single-rep (their episode
        costs dominate variance)."""
        import statistics as _st
        return _st.median([fn() for _ in range(3)])

    @staticmethod
    def _crc_upper(path):
        import zlib as _zlib
        v = 0
        with open(path, "rb") as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b""):
                v = _zlib.crc32(chunk.upper(), v)
        return v

    def _prepare(self):
        workdir = tempfile.mkdtemp(prefix="mtbfc_")
        self.addCleanup(lambda: shutil.rmtree(workdir, ignore_errors=True))
        path = os.path.join(workdir, "in.bin")
        with open(_FIXTURE, "rb") as src, open(path, "wb") as dst:
            shutil.copyfileobj(src, dst, length=1 << 20)
            dst.truncate(_BYTES)
        return path

    def test_throughput_vs_failure_count(self):
        path = self._prepare()
        size = os.path.getsize(path)
        want_hash = self._crc_upper(path)

        plugin_dir = tempfile.mkdtemp(prefix="mtbfp_")
        self.addCleanup(lambda: shutil.rmtree(plugin_dir, ignore_errors=True))
        sys.path.insert(0, plugin_dir)
        curve = []
        try:
            spec0 = _write_payload(plugin_dir, 0, 0, "mtbf_clean")
            got, t_clean = self._stream_hash(spec0, path)
            t_clean = self._median3(
                lambda: self._stream_hash(spec0, path)[1])
            self.assertEqual(got, want_hash, "clean run not exact")
            clean_mbps = size / t_clean / 1e6
            print("\nMTBF-COUNT baseline size=%.2fGiB wall=%.2fs "
                  "throughput=%.0fMB/s" % (size / 1073741824, t_clean,
                                           clean_mbps), flush=True)
            self.assertGreater(t_clean, 1.5,
                               "baseline too short to space failures")

            for target in _FAILURES:
                for f in glob.glob(os.path.join(plugin_dir, "s-*")):
                    os.unlink(f)
                seg = max(1, size // (target + 1))
                spec = _write_payload(plugin_dir, seg, target,
                                      "mtbf_f%d" % target)
                got, dt = self._stream_hash(spec, path)
                self.assertEqual(got, want_hash,
                                 "failures=%d: output not exact" % target)
                kfiles = sorted(glob.glob(os.path.join(plugin_dir, "s-*")))
                kill_ts = sorted(float(open(f).read()) for f in kfiles)
                gaps = [b - a for a, b in zip(kill_ts, kill_ts[1:])]
                obs = statistics.median(gaps) if gaps else float("inf")
                mbps = size / dt / 1e6
                curve.append((target, obs, len(kfiles), dt, mbps))
                print("MTBF-COUNT failures=%d observed_mtbf=%.2fs kills=%d "
                      "wall=%.2fs throughput=%.0fMB/s tax=%.2fs"
                      % (target, obs, len(kfiles), dt, mbps, dt - t_clean),
                      flush=True)
        finally:
            sys.path.remove(plugin_dir)

        for target, obs, nkills, dt, mbps in curve:
            self.assertGreaterEqual(
                nkills, max(1, target // 2),
                "failures=%d: only %d kills landed" % (target, nkills))
        by_target = {c[0]: c for c in curve}
        tax1 = by_target[1][3] - t_clean
        tax100 = by_target[100][3] - t_clean
        self.assertGreater(tax100, tax1)
        # Measured (2026-12-23): ~1.3 s of wall tax per kill in stream
        # mode (supervisor episodes serialize) -- at MTBF=0.1s that is
        # a 13x slowdown, at MTBF=10s ~13% on a 10s baseline, and it
        # amortizes to <0.1% at training-realistic MTBF (minutes+).
        # The bound here is sanity (completes, per-kill cost finite),
        # not a performance claim -- the printed curve is the claim.
        self.assertLess(tax100 / 100.0, 2.5,
                        "per-kill tax %.2fs unbounded" % (tax100 / 100.0))

        # ProcessPool baseline on the SAME input, prep inside the timer
        # (read happens before t0 only to avoid double-holding RAM in
        # the parent; slicing copies + pickle transport are timed).
        with open(path, "rb") as fh:
            raw = fh.read()
        t0 = time.monotonic()
        with get_context("fork").Pool(_WORKERS) as pool:
            parts = pool.map(_upper, [raw[i:i + (1 << 22)]
                                      for i in range(0, len(raw), 1 << 22)])
        pool_dt = time.monotonic() - t0
        self.assertEqual(b"".join(parts), raw.upper())
        pool_mbps = size / pool_dt / 1e6
        print("MTBF-COUNT processpool_clean wall=%.2fs throughput=%.0fMB/s"
              % (pool_dt, pool_mbps), flush=True)
        self.assertGreaterEqual(
            clean_mbps, pool_mbps * 0.9,
            "forkrun-clean %.0f MB/s < 0.9x ProcessPool %.0f MB/s"
            % (clean_mbps, pool_mbps))


    def test_throughput_vs_failure_count_map(self):
        """Same fixture/kill design through map() instead of stream():
        recovery cost per kill in map mode vs stream mode (stream
        episodes serialize at ~1.3 s/kill; map-mode headline showed
        ~0.1 s-class episodes). Prints MTBF-MAP curve lines."""
        # Full 10 GiB fixture: at map's ~1.3-1.6 GB/s clean rate this
        # is the ~10 s baseline (stream arm's 3.6 GiB truncation was
        # sized for stream's ~360 MB/s). No truncation copy needed.
        path = _FIXTURE
        size = os.path.getsize(path)
        want_hash = self._crc_upper(path)

        def run_map(spec):
            t0 = time.monotonic()
            out = forkrun.map(spec, path, nodes=1, workers=_WORKERS,
                              orchestrator=True, order="index")
            dt = time.monotonic() - t0
            import zlib as _zlib
            v = 0
            for rec in out:
                v = _zlib.crc32(bytes(rec), v)
            return v, dt

        plugin_dir = tempfile.mkdtemp(prefix="mtbfm_")
        self.addCleanup(lambda: shutil.rmtree(plugin_dir, ignore_errors=True))
        sys.path.insert(0, plugin_dir)
        curve = []
        try:
            spec0 = _write_payload(plugin_dir, 0, 0, "mtbfm_clean")
            got, t_clean = run_map(spec0)
            t_clean = self._median3(lambda: run_map(spec0)[1])
            self.assertEqual(got, want_hash, "map clean run not exact")
            print("\nMTBF-MAP baseline wall=%.2fs throughput=%.0fMB/s"
                  % (t_clean, size / t_clean / 1e6), flush=True)
            for target in _FAILURES:
                for f in glob.glob(os.path.join(plugin_dir, "s-*")):
                    os.unlink(f)
                seg = max(1, size // (target + 1))
                spec = _write_payload(plugin_dir, seg, target,
                                      "mtbfm_f%d" % target)
                got, dt = run_map(spec)
                self.assertEqual(got, want_hash,
                                 "map failures=%d: output not exact" % target)
                kfiles = sorted(glob.glob(os.path.join(plugin_dir, "s-*")))
                kill_ts = sorted(float(open(f).read()) for f in kfiles)
                gaps = [b - a for a, b in zip(kill_ts, kill_ts[1:])]
                obs = statistics.median(gaps) if gaps else float("inf")
                mbps = size / dt / 1e6
                curve.append((target, obs, len(kfiles), dt, mbps))
                print("MTBF-MAP failures=%d observed_mtbf=%.2fs kills=%d "
                      "wall=%.2fs throughput=%.0fMB/s tax=%.2fs "
                      "per_kill=%.2fs"
                      % (target, obs, len(kfiles), dt, mbps,
                         dt - t_clean,
                         (dt - t_clean) / max(1, len(kfiles))), flush=True)
        finally:
            sys.path.remove(plugin_dir)
        for target, obs, nkills, dt, mbps in curve:
            self.assertGreaterEqual(
                nkills, max(1, target // 2),
                "map failures=%d: only %d kills landed" % (target, nkills))
        by_target = {c[0]: c for c in curve}
        self.assertGreater(by_target[100][3] - t_clean,
                           by_target[1][3] - t_clean)


    def test_throughput_vs_failure_count_stream_large(self):
        """Stream arm at full-fixture scale (10 GiB, no sleep): clean
        vs 1/10/100 segment-gated kills through stream(order=index)
        with the coalescing pump. Pairs with the map arm table."""
        size = os.path.getsize(_FIXTURE)
        want_hash = self._crc_upper(_FIXTURE)

        def run_stream(spec):
            import zlib as _zlib
            v = 0
            t0 = time.monotonic()
            for rec in forkrun.stream(spec, _FIXTURE, nodes=1,
                                      workers=_WORKERS,
                                      orchestrator=True, order="index"):
                v = _zlib.crc32(bytes(rec), v)
            return v, time.monotonic() - t0

        plugin_dir = tempfile.mkdtemp(prefix="mtbfs_")
        self.addCleanup(lambda: shutil.rmtree(plugin_dir, ignore_errors=True))
        sys.path.insert(0, plugin_dir)
        curve = []
        try:
            spec0 = _write_payload(plugin_dir, 0, 0, "mtbfs_clean")
            got, t_clean = run_stream(spec0)
            t_clean = self._median3(lambda: run_stream(spec0)[1])
            self.assertEqual(got, want_hash, "stream clean not exact")
            print("\nMTBF-STREAM10G baseline wall=%.2fs throughput=%.0fMB/s"
                  % (t_clean, size / t_clean / 1e6), flush=True)
            for target in _FAILURES:
                for f in glob.glob(os.path.join(plugin_dir, "s-*")):
                    os.unlink(f)
                seg = max(1, size // (target + 1))
                spec = _write_payload(plugin_dir, seg, target,
                                      "mtbfs_f%d" % target)
                got, dt = run_stream(spec)
                self.assertEqual(got, want_hash,
                                 "stream failures=%d: not exact" % target)
                kfiles = sorted(glob.glob(os.path.join(plugin_dir, "s-*")))
                kill_ts = sorted(float(open(f).read()) for f in kfiles)
                gaps = [b - a for a, b in zip(kill_ts, kill_ts[1:])]
                obs = statistics.median(gaps) if gaps else float("inf")
                mbps = size / dt / 1e6
                curve.append((target, obs, len(kfiles), dt, mbps))
                print("MTBF-STREAM10G failures=%d observed_mtbf=%.2fs "
                      "kills=%d wall=%.2fs throughput=%.0fMB/s tax=%.2fs "
                      "per_kill=%.2fs"
                      % (target, obs, len(kfiles), dt, mbps, dt - t_clean,
                         (dt - t_clean) / max(1, len(kfiles))), flush=True)
        finally:
            sys.path.remove(plugin_dir)
        for target, obs, nkills, dt, mbps in curve:
            self.assertGreaterEqual(
                nkills, max(1, target // 2),
                "stream failures=%d: only %d kills landed" % (target, nkills))


if __name__ == "__main__":
    unittest.main()
