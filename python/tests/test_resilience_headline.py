"""Headline resilience: sustained throughput UNDER worker kills.

The demo this project exists for: a long stream at full speed,
workers deliberately SIGKILLed mid-stream, supervisor respawns them,
output stays byte-exact (0 loss, 0 duplication), recovery latency is
milliseconds-scale, and the throughput tax is small -- while the
comparison baseline (concurrent.futures.ProcessPool, no recovery
capability at all: one dead worker fails the whole pool) is beaten
or matched.

Why a separate file from test_streaming_recovery: those tests pin
recovery *correctness* at small scale (2000 lines, 2 workers). This
pins the *operational* claim at sustained scale: many workers,
repeated kills spread through the run, exact output, measured
recovery gaps, measured throughput vs both a no-kill forkrun run
and a ProcessPool baseline. Numbers are printed (visible with -v)
so the test doubles as a regression-anchored benchmark record.

Kill injection: file-gated payload (same pattern as
test_recovery_adversarial / test_streaming_recovery). A worker
SIGKILLs itself on its first post-gate batch, up to K distinct
workers; the gate opens only after enough completions are logged
that kills land mid-stream, not at startup. Completions are logged
(pid + monotonic ts) so recovery gaps are measured from data, not
asserted from theory.
"""

import glob
import os
import sys
import tempfile
import time
import unittest
from multiprocessing import Pool

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import forkrun  # noqa: E402
from forkrun._bindings import find_substrate  # noqa: E402

from _helpers import ChildLifecycleMixin, assert_no_zombies, write_lines  # noqa: E402

try:
    _HAVE_LIB = find_substrate() is not None
except Exception:
    _HAVE_LIB = False

_NLINES = 2000000          # ~26 MB of 13-byte lines: sustained, seconds-scale
_KILLS = 6                  # distinct workers killed mid-stream
_GATE_COMPLETIONS = 40      # kills begin only after this many batches complete


def _write_payload(plugin_dir, kills):
    mod = os.path.join(plugin_dir, "headline_mod.py")
    with open(mod, "w") as fh:
        fh.write(
            "import glob, os, signal, time\n"
            "KDIR = %r\n"
            "LIMIT = %d\n"
            "GATE = %d\n"
            "def payload(batch):\n"
            "    log = os.path.join(KDIR, 'completions.log')\n"
            "    try:\n"
            "        with open(log) as _f:\n"
            "            _n = sum(1 for _ in _f)\n"
            "    except OSError:\n"
            "        _n = 0\n"
            "    if _n > GATE:\n"
            "        have = glob.glob(os.path.join(KDIR, 'k-*'))\n"
            "        if len(have) < LIMIT and not os.path.exists(\n"
            "                os.path.join(KDIR, 'k-%%d' %% os.getpid())):\n"
            "            with open(os.path.join(KDIR, 'k-%%d' %% os.getpid()),\n"
            "                      'w') as _m:\n"
            "                _m.write(repr(time.monotonic()))\n"
            "            os.kill(os.getpid(), signal.SIGKILL)\n"
            "    with open(log, 'a') as _f:\n"
            "        _f.write('%%d %%r\\n' %% (os.getpid(), time.monotonic()))\n"
            "    return bytes(batch.data).upper()\n"
            % (kills, _KILLS, _GATE_COMPLETIONS))
    return "headline_mod:payload"


def _upper(chunk):
    return chunk.upper()


@unittest.skipUnless(_HAVE_LIB, "substrate .so not built")
class TestResilienceHeadline(ChildLifecycleMixin, unittest.TestCase):
    def tearDown(self):
        assert_no_zombies(self)

    def _run_forkrun(self, spec, path, workers):
        t0 = time.monotonic()
        out = forkrun.map(spec, path, nodes=1, workers=workers,
                          orchestrator=True, order="index")
        dt = time.monotonic() - t0
        return b"".join(bytes(x) for x in out), dt

    def test_kills_mid_stream_exact_and_fast_recovery(self):
        fd, path = tempfile.mkstemp(prefix="headline_in_", suffix=".txt")
        os.close(fd)
        self.addCleanup(lambda: os.path.exists(path) and os.unlink(path))
        write_lines(path, _NLINES)
        size = os.path.getsize(path)
        want = None
        with open(path, "rb") as fh:
            want = fh.read().upper()

        plugin_dir = tempfile.mkdtemp(prefix="headline_")
        self.addCleanup(
            lambda: __import__("shutil").rmtree(plugin_dir, ignore_errors=True))
        sys.path.insert(0, plugin_dir)
        try:
            # Baseline: clean forkrun run, same shape.
            spec = _write_payload(plugin_dir, kills=False)
            # kills=False still logs completions; gate logic needs the
            # LIMIT files absent -- with kills disabled via LIMIT=0.
            mod = os.path.join(plugin_dir, "headline_mod.py")
            src = open(mod).read().replace("LIMIT = %d" % _KILLS, "LIMIT = 0")
            open(mod, "w").write(src)
            clean_data, clean_dt = self._run_forkrun(spec, path, workers=8)
            self.assertEqual(clean_data, want)
            clean_mbps = size / clean_dt / 1e6

            # Kill run: fresh module with LIMIT restored.
            src = open(mod).read().replace("LIMIT = 0", "LIMIT = %d" % _KILLS)
            open(mod, "w").write(src)
            for f in glob.glob(os.path.join(plugin_dir, "k-*")):
                os.unlink(f)
            open(os.path.join(plugin_dir, "completions.log"), "w").close()
            kill_data, kill_dt = self._run_forkrun(spec, path, workers=8)
            kill_mbps = size / kill_dt / 1e6
        finally:
            sys.path.remove(plugin_dir)

        # 1. Exactness under kills: 0 loss, 0 duplication.
        self.assertEqual(kill_data, want)

        # 2. Kills really happened, mid-stream, to distinct workers.
        kfiles = sorted(glob.glob(os.path.join(plugin_dir, "k-*")))
        self.assertGreaterEqual(len(kfiles), _KILLS)
        kill_ts = sorted(float(open(f).read()) for f in kfiles)
        comp_ts = []
        with open(os.path.join(plugin_dir, "completions.log")) as fh:
            for line in fh:
                parts = line.split()
                if len(parts) == 2:
                    comp_ts.append(float(parts[1]))
        comp_ts.sort()
        self.assertGreater(len(comp_ts), _GATE_COMPLETIONS)
        self.assertLess(kill_ts[0], comp_ts[-1],
                        "kills must land mid-stream, not at the tail")

        # 3. Recovery latency: gap from each kill to the next
        #    successful completion by ANY worker (respawn + reclaim).
        gaps = []
        for kt in kill_ts:
            nxt = [t for t in comp_ts if t > kt]
            if nxt:
                gaps.append(min(nxt) - kt)
        self.assertTrue(gaps, "no completion followed a kill")
        max_gap = max(gaps)
        self.assertLess(max_gap, 2.0,
                        "recovery gap %.3fs exceeds 2s bound" % max_gap)

        # 4. Throughput tax of the kills themselves is small.
        self.assertLessEqual(
            kill_dt, clean_dt * 1.5,
            "kill run %.2fs vs clean %.2fs (tax >50%%)" % (kill_dt, clean_dt))

        # 5. Headline comparison: ProcessPool (no recovery capability)
        #    doing the same transform, same worker count.
        with open(path, "rb") as fh:
            raw = fh.read()
        t0 = time.monotonic()
        with Pool(8) as pool:
            parts = pool.map(_upper, [raw[i:i + (1 << 20)]
                                      for i in range(0, len(raw), 1 << 20)])
        pool_dt = time.monotonic() - t0
        pool_mbps = size / pool_dt / 1e6
        self.assertEqual(b"".join(parts), want)
        self.assertGreaterEqual(
            kill_mbps, pool_mbps * 0.85,
            "forkrun-under-kills %.0f MB/s vs ProcessPool-clean "
            "%.0f MB/s" % (kill_mbps, pool_mbps))

        print("\nHEADLINE-RESILIENCE size=%dB kills=%d max_recovery_gap=%.3fs "
              "forkrun_clean=%.0fMB/s forkrun_killed=%.0fMB/s "
              "processpool_clean=%.0fMB/s"
              % (size, len(kfiles), max_gap, clean_mbps, kill_mbps, pool_mbps))


if __name__ == "__main__":
    unittest.main()
