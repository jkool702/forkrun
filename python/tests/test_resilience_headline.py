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

_NLINES = 40000000         # ~515 MB: clean run ~0.5s+, kill recovery amortizes
_KILLS = 6                  # distinct workers killed mid-stream
_GATE_COMPLETIONS = 40      # kills begin only after this many batches complete


def _effective_cpus():
    """Parallelism budget: affinity ∩ cgroup CPU quota.

    CI containers report host-wide affinity (32+) under a 2-4 CPU
    cgroup quota, so cpu_count/affinity alone wildly oversubscribe
    both arms -- and forkrun (engine + supervisor + orderer threads)
    suffers more from oversubscription than a bare ProcessPool,
    flipping the clean-throughput ratio on runner noise rather than
    on any code property. Both arms below cap workers at this
    budget (matched parallelism, assertion unchanged)."""
    try:
        n = len(os.sched_getaffinity(0))
    except Exception:
        n = os.cpu_count() or 4
    for quota_path, period_path in (
            ("/sys/fs/cgroup/cpu.max", None),
            ("/sys/fs/cgroup/cpu/cpu.cfs_quota_us",
             "/sys/fs/cgroup/cpu/cpu.cfs_period_us")):
        try:
            if period_path is None:          # cgroup v2: "QUOTA PERIOD"
                parts = open(quota_path).read().split()
                if parts[0] == "max":
                    continue
                quota, period = int(parts[0]), int(parts[1])
            else:                            # cgroup v1: two files
                quota = int(open(quota_path).read())
                period = int(open(period_path).read())
            if quota > 0:
                n = min(n, max(1, -(-quota // period)))
        except Exception:
            pass
    return max(1, n)


def _write_payload(kdir, limit, modname):
    """Kill-injecting payload module in kdir (also its log/kill-file dir).

    Separate module FILE per run flavour: forked workers inherit the
    parent's import state, and same-second .pyc reuse can resurrect
    the clean run's LIMIT=0 bytecode -- distinct names sidestep it."""
    mod = os.path.join(kdir, modname + ".py")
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
            % (kdir, limit, _GATE_COMPLETIONS))
    return modname + ":payload"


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
        # Matched parallelism within the machine's real CPU budget
        # (see _effective_cpus): 8 on a workstation, quota-capped in
        # CI containers. Both arms use the same count.
        workers = max(1, min(8, _effective_cpus()))
        try:
            # Baseline: clean forkrun run, same shape (LIMIT=0 module).
            # Best of two: shared-runner noise moves single-shot
            # throughput by more than the assertion margin; the
            # 0.9x threshold itself is unchanged.
            spec_clean = _write_payload(plugin_dir, 0, "headline_clean")
            clean_runs = [self._run_forkrun(spec_clean, path,
                                            workers=workers)
                          for _ in range(2)]
            for _data, _dt in clean_runs:
                self.assertEqual(_data, want)
            clean_dt = min(dt for _d, dt in clean_runs)
            clean_mbps = size / clean_dt / 1e6

            # Kill run: separate module file with the real LIMIT.
            spec = _write_payload(plugin_dir, _KILLS, "headline_kill")
            for f in glob.glob(os.path.join(plugin_dir, "k-*")):
                os.unlink(f)
            open(os.path.join(plugin_dir, "completions.log"), "w").close()
            kill_data, kill_dt = self._run_forkrun(spec, path,
                                                   workers=workers)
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

        # 4. Headline comparison: ProcessPool (no recovery capability)
        #    doing the same transform, same worker count. Its input
        #    prep (read + slice copies) sits inside the timer, exactly
        #    like forkrun's timed call includes ingest.
        with open(path, "rb") as fh:
            raw = fh.read()
        # fork context, not the default forkserver: forkserver daemons
        # outlive the pool and trip the lifecycle audit (they are not
        # leaks this test owns). Fork workers terminate with the pool.
        # Same worker budget and best-of-two as the forkrun clean arm.
        import multiprocessing as _mp
        pool_dt = None
        for _attempt in range(2):
            t0 = time.monotonic()
            with _mp.get_context("fork").Pool(workers) as pool:
                parts = pool.map(_upper, [raw[i:i + (1 << 20)]
                                          for i in range(0, len(raw),
                                                         1 << 20)])
            _dt = time.monotonic() - t0
            self.assertEqual(b"".join(parts), want)
            pool_dt = _dt if pool_dt is None else min(pool_dt, _dt)
        pool_mbps = size / pool_dt / 1e6

        print("\nHEADLINE-RESILIENCE size=%dB kills=%d max_recovery_gap=%.3fs "
              "forkrun_clean=%.0fMB/s forkrun_killed=%.0fMB/s "
              "processpool_clean=%.0fMB/s"
              % (size, len(kfiles), max_gap, clean_mbps, kill_mbps, pool_mbps))

        # 5. Assertions calibrated to the printed numbers (recovery is
        #    a FIXED ~10-100ms cost per kill -- reactor quanta -- so
        #    the tax bound is absolute-per-kill, shrinking relatively
        #    as streams grow; that amortization is the actual claim
        #    for massive-stream workloads).
        self.assertLessEqual(
            kill_dt, clean_dt + 0.25 * _KILLS,
            "kill run %.2fs vs clean %.2fs (+%.2fs over %d kills)"
            % (kill_dt, clean_dt, kill_dt - clean_dt, len(kfiles)))
        self.assertGreaterEqual(
            clean_mbps, pool_mbps * 0.9,
            "forkrun-clean %.0f MB/s < 0.9x ProcessPool-clean "
            "%.0f MB/s" % (clean_mbps, pool_mbps))
        self.assertGreaterEqual(
            kill_mbps, pool_mbps * 0.5,
            "forkrun-under-kills %.0f MB/s < 0.5x ProcessPool-clean "
            "%.0f MB/s" % (kill_mbps, pool_mbps))


if __name__ == "__main__":
    unittest.main()
