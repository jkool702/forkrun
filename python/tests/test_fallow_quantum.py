"""Physical Fallow quantum/telemetry tests (default 8 MiB).

Exercises the real `fr_py_fallow_phys` -> `ring_fallow_phys_main` path via
a fresh Python child (no ring_init; state==NULL) with a real pipe carrying
PhysPackets and a real memfd.  An LD_PRELOAD probe (plugins/fallow_probe.c)
logs every actual fallocate64/fallocate PUNCH_HOLE call and can inject
ENOSPC failures, so alignment, continuity, frontier, retry, and fail-closed
behavior are asserted against the real syscall call sites, not a mock.
The Bash frontend is exercised independently through frun.bash (same
startup env parsing and embedded physical-Fallow loadable).
"""

import ctypes
import json
import os
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
SUBSTRATE = Path(os.environ.get("FORKRUN_LIB") or
                 (REPO / "python" / "forkrun" / "libforkrun_python.so"))
PROBE_SRC = HERE / "plugins" / "fallow_probe.c"
FRUN = REPO / "frun.bash"
PAGE = os.sysconf("SC_PAGE_SIZE")
POLICIES = ("4K", "2M", "4M", "8M")
TOKEN_BYTES = {"4K": 4096, "2M": 2 * 1024 * 1024,
               "4M": 4 * 1024 * 1024, "8M": 8 * 1024 * 1024}
DEFAULT_BYTES = TOKEN_BYTES["8M"]

_FALLOW_CHILD = r'''
import ctypes, sys
lib = ctypes.CDLL(sys.argv[1])
lib.fr_py_fallow_phys.argtypes = [ctypes.c_int, ctypes.c_int]
lib.fr_py_fallow_phys.restype = ctypes.c_int
rc = lib.fr_py_fallow_phys(int(sys.argv[2]), int(sys.argv[3]))
sys.exit(int(rc) & 0xff)
'''


def _pattern(offset, length):
    return bytes(((offset + i) * 7 + 13) & 0xff for i in range(length))


def _fill_memfd(fd, size, block=65536):
    off = 0
    while off < size:
        n = min(block, size - off)
        os.pwrite(fd, _pattern(off, n), off)
        off += n


def _parse_probe(path):
    calls = []
    if not os.path.exists(path):
        return calls
    with open(path) as fh:
        lines = fh.readlines()
    for line in lines:
        parts = line.rstrip("\n").split("\t")
        if len(parts) != 5:
            continue
        calls.append({"call": int(parts[0]), "off": int(parts[1]),
                      "len": int(parts[2]), "rc": int(parts[3]),
                      "errno": int(parts[4])})
    return calls


@unittest.skipUnless(SUBSTRATE.exists(), "libforkrun_python.so not built")
class TestFallowQuantum(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="fallow-quantum-")
        cls.probe = os.path.join(cls.tmp, "fallow_probe.so")
        subprocess.run(
            ["gcc", "-O2", "-shared", "-fPIC", "-o", cls.probe,
             str(PROBE_SRC), "-ldl"],
            check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _run_fallow(self, *, policy=None, invalid_empty=False, packets=(),
                    size=None, write_pattern=False, telemetry=True,
                    fail_first=None, read_ranges=(), env_extra=None,
                    trailing_bytes=b""):
        tmp = tempfile.mkdtemp(prefix="fallow-run-", dir=self.tmp)
        try:
            if size is None:
                size = max((o + l for o, l in packets), default=0)
            memfd = os.memfd_create("test_fallow_input")
            os.ftruncate(memfd, size)
            if write_pattern:
                _fill_memfd(memfd, size)
            blocks_before = os.fstat(memfd).st_blocks * 512
            rfd, wfd = os.pipe()
            tel_path = os.path.join(tmp, "telemetry.json")
            log_path = os.path.join(tmp, "probe.log")
            env = dict(os.environ)
            for k in ("FORKRUN_FALLOW_QUANTUM", "FORKRUN_FALLOW_TELEMETRY",
                      "FALLOW_FAIL_FIRST", "FALLOW_PROBE_LOG"):
                env.pop(k, None)
            base_preload = env.get("LD_PRELOAD", "")
            env["LD_PRELOAD"] = ((base_preload + ":" + self.probe)
                                 if base_preload else self.probe)
            env["FALLOW_PROBE_LOG"] = log_path
            if fail_first is not None:
                env["FALLOW_FAIL_FIRST"] = str(fail_first)
            if policy is not None:
                env["FORKRUN_FALLOW_QUANTUM"] = policy
            elif invalid_empty:
                env["FORKRUN_FALLOW_QUANTUM"] = ""
            if telemetry:
                env["FORKRUN_FALLOW_TELEMETRY"] = tel_path
            if env_extra:
                env.update(env_extra)
            p = subprocess.Popen(
                [sys.executable, "-c", _FALLOW_CHILD, str(SUBSTRATE),
                 str(rfd), str(memfd)],
                pass_fds=(rfd, memfd), env=env,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            os.close(rfd)
            try:
                for off, ln in packets:
                    os.write(wfd, struct.pack("<QQ", off, ln))
                if trailing_bytes:
                    os.write(wfd, trailing_bytes)
            finally:
                os.close(wfd)
            stdout, stderr = p.communicate(timeout=60)
            blocks_after = os.fstat(memfd).st_blocks * 512
            size_after = os.fstat(memfd).st_size
            reads = {}
            for off, ln in read_ranges:
                reads[(off, ln)] = os.pread(memfd, ln, off)
            telemetry_data = None
            if os.path.exists(tel_path):
                with open(tel_path) as tfh:
                    telemetry_data = json.load(tfh)
            calls = _parse_probe(log_path)
            os.close(memfd)
            return {
                "rc": p.returncode, "stdout": stdout, "stderr": stderr,
                "calls": calls, "telemetry": telemetry_data,
                "tel_path": tel_path, "log_path": log_path,
                "blocks_before": blocks_before, "blocks_after": blocks_after,
                "size_after": size_after, "reads": reads, "size": size,
            }
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    def test_default_and_valid_policy_tokens(self):
        for policy, expect_q in [(None, DEFAULT_BYTES), ("4K", 4096),
                                 ("2M", 2 << 20), ("4M", 4 << 20),
                                 ("8M", 8 << 20)]:
            with self.subTest(policy=policy):
                res = self._run_fallow(
                    policy=policy, size=4096, telemetry=True)
                self.assertEqual(res["rc"], 0, res["stderr"])
                self.assertEqual(res["calls"], [])
                tel = res["telemetry"]
                self.assertIsNotNone(tel)
                self.assertEqual(tel["schema"],
                                 "forkrun_fallow_phys_telemetry_v1")
                self.assertEqual(tel["quantum"], expect_q)
                self.assertEqual(tel["base_page_size"], PAGE)
                self.assertEqual(tel["ack_packets"], 0)
                self.assertEqual(tel["punch_success"], 0)
                self.assertEqual(tel["final_limit"], 0)
                self.assertEqual(tel["final_residual_tail"], 0)
                self.assertEqual(tel["exit_clean"], 1)

    def test_invalid_quantum_rejected_clearly(self):
        for bad in ("", "0", "4k", "4096", "2MB", "16M", "-1", "2M ",
                    "999999999999999999999999999", "2Mx"):
            with self.subTest(bad=bad):
                res = self._run_fallow(policy=bad, invalid_empty=(bad == ""),
                                       size=4096, telemetry=False)
                self.assertNotEqual(res["rc"], 0)
                self.assertIn("FORKRUN_FALLOW_QUANTUM", res["stderr"])
                self.assertEqual(res["calls"], [])
                self.assertFalse(os.path.exists(res["tel_path"]))

    def test_boundary_alignment_and_thresholds(self):
        for policy in POLICIES:
            Q = TOKEN_BYTES[policy]
            sizes = {0, 4095, 4096, 4097, Q, Q + 4096,
                     2 * Q + 4096, 2 * Q + Q // 2}
            if Q > 4096:
                sizes.update({Q - 4096, Q - 1})
            for size in sorted(sizes):
                with self.subTest(policy=policy, size=size):
                    packets = [] if size == 0 else [(0, size)]
                    res = self._run_fallow(policy=policy, packets=packets,
                                           size=size, telemetry=True)
                    self.assertEqual(res["rc"], 0, res["stderr"])
                    aligned = (size // Q) * Q
                    calls = res["calls"]
                    if aligned == 0:
                        self.assertEqual(calls, [])
                    else:
                        self.assertEqual(len(calls), 1)
                        c = calls[0]
                        self.assertEqual((c["off"], c["len"], c["rc"],
                                          c["errno"]),
                                         (0, aligned, 0, 0))
                    for c in calls:
                        self.assertGreater(c["len"], 0)
                        self.assertEqual(c["off"] % PAGE, 0)
                        self.assertEqual(c["len"] % PAGE, 0)
                        self.assertEqual(c["off"] % Q, 0)
                        self.assertEqual((c["off"] + c["len"]) % Q, 0)
                        self.assertLessEqual(c["off"] + c["len"], size)
                    tel = res["telemetry"]
                    self.assertEqual(tel["quantum"], Q)
                    self.assertEqual(tel["base_page_size"], PAGE)
                    self.assertEqual(tel["ack_packets"], 0 if size == 0 else 1)
                    self.assertEqual(tel["punch_success"],
                                     0 if aligned == 0 else 1)
                    self.assertEqual(tel["punch_failures"], 0)
                    self.assertEqual(tel["bytes_punched"], aligned)
                    self.assertEqual(tel["final_limit"], size)
                    self.assertEqual(tel["final_last_punched"], aligned)
                    self.assertEqual(tel["final_residual_tail"],
                                     size - aligned)
                    self.assertEqual(tel["max_quantum_residual"],
                                     size % Q if size else 0)
                    if aligned:
                        self.assertEqual(tel["punch_min_len"], aligned)
                        self.assertEqual(tel["punch_max_len"], aligned)
                    self.assertEqual(res["size_after"], size)

    def test_multi_packet_threshold_and_coalescing(self):
        for policy in POLICIES:
            Q = TOKEN_BYTES[policy]
            half = Q // 2
            packets = [
                (0, half), (half, half), (Q, half),
                (Q + half, half), (2 * Q, Q + half),
                (3 * Q + half, 5 * Q),
            ]
            size = 8 * Q + half
            with self.subTest(policy=policy):
                res = self._run_fallow(policy=policy, packets=packets,
                                       size=size, telemetry=True)
                self.assertEqual(res["rc"], 0, res["stderr"])
                self.assertEqual(
                    [(c["off"], c["len"], c["rc"]) for c in res["calls"]],
                    [(0, Q, 0), (Q, Q, 0), (2 * Q, Q, 0),
                     (3 * Q, 5 * Q, 0)])
                tel = res["telemetry"]
                self.assertEqual(tel["ack_packets"], len(packets))
                self.assertEqual(tel["punch_success"], 4)
                self.assertEqual(tel["bytes_punched"], 8 * Q)
                self.assertEqual(tel["punch_min_len"], Q)
                self.assertEqual(tel["punch_max_len"], 5 * Q)
                self.assertAlmostEqual(tel["punch_mean_len"], 2 * Q,
                                       places=3)
                self.assertEqual(tel["final_limit"], size)
                self.assertEqual(tel["final_last_punched"], 8 * Q)
                self.assertEqual(tel["final_residual_tail"], half)
                self.assertEqual(tel["max_quantum_residual"], half)
                self.assertEqual(tel["max_gap_observed"],
                                 size - 3 * Q)
                self.assertEqual(tel["max_punch_gap"],
                                 size - 3 * Q)
                self.assertEqual(tel["max_gap_after_punch"], half)

    def test_out_of_order_overlap_duplicate_and_gap_close(self):
        for policy in POLICIES:
            Q = TOKEN_BYTES[policy]
            packets = [
                (2 * Q, Q), (0, Q), (0, Q), (Q // 2, Q // 2),
                (Q, Q), (5 * Q, Q), (3 * Q, 2 * Q),
            ]
            size = 6 * Q
            with self.subTest(policy=policy):
                res = self._run_fallow(policy=policy, packets=packets,
                                       size=size, telemetry=True)
                self.assertEqual(res["rc"], 0, res["stderr"])
                self.assertEqual(
                    [(c["off"], c["len"], c["rc"]) for c in res["calls"]],
                    [(0, Q, 0), (Q, 2 * Q, 0), (3 * Q, 3 * Q, 0)])
                tel = res["telemetry"]
                self.assertEqual(tel["ack_packets"], len(packets))
                self.assertEqual(tel["punch_success"], 3)
                self.assertEqual(tel["bytes_punched"], 6 * Q)
                self.assertEqual(tel["punch_min_len"], Q)
                self.assertEqual(tel["punch_max_len"], 3 * Q)
                self.assertEqual(tel["final_limit"], 6 * Q)
                self.assertEqual(tel["final_last_punched"], 6 * Q)
                self.assertEqual(tel["final_residual_tail"], 0)
                self.assertEqual(tel["max_quantum_residual"], 0)

    def test_gap_never_closed_at_eof_no_unsafe_punch(self):
        for policy in POLICIES:
            Q = TOKEN_BYTES[policy]
            with self.subTest(policy=policy):
                res = self._run_fallow(policy=policy,
                                       packets=[(2 * Q, Q)],
                                       size=3 * Q, telemetry=True)
                self.assertEqual(res["rc"], 0, res["stderr"])
                self.assertEqual(res["calls"], [])
                tel = res["telemetry"]
                self.assertEqual(tel["final_limit"], 0)
                self.assertEqual(tel["final_last_punched"], 0)
                self.assertEqual(tel["final_residual_tail"], 0)
                self.assertEqual(tel["exit_clean"], 1)

    def test_failed_punch_retry_and_no_skip(self):
        for policy in ("4K", "2M"):
            Q = TOKEN_BYTES[policy]
            with self.subTest(policy=policy, mode="retry"):
                res = self._run_fallow(
                    policy=policy, packets=[(0, Q), (Q, Q)],
                    size=2 * Q, telemetry=True, fail_first=1)
                self.assertEqual(res["rc"], 0, res["stderr"])
                self.assertEqual(
                    [(c["off"], c["len"], c["rc"], c["errno"])
                     for c in res["calls"]],
                    [(0, Q, -1, 28), (0, 2 * Q, 0, 0)])
                tel = res["telemetry"]
                self.assertEqual(tel["punch_attempts"], 2)
                self.assertEqual(tel["punch_success"], 1)
                self.assertEqual(tel["punch_failures"], 1)
                self.assertEqual(tel["retry_attempts"], 1)
                self.assertEqual(tel["bytes_punched"], 2 * Q)
                self.assertEqual(tel["punch_min_len"], 2 * Q)
                self.assertEqual(tel["punch_max_len"], 2 * Q)
                self.assertEqual(tel["final_last_punched"], 2 * Q)
                self.assertEqual(tel["final_residual_tail"], 0)
                self.assertEqual(res["stderr"].count("PUNCH_HOLE"), 1)
            with self.subTest(policy=policy, mode="all_fail"):
                res = self._run_fallow(
                    policy=policy, packets=[(0, Q), (Q, Q)],
                    size=2 * Q, telemetry=True, fail_first=-1)
                self.assertEqual(res["rc"], 0, res["stderr"])
                self.assertEqual(
                    [(c["off"], c["len"], c["rc"], c["errno"])
                     for c in res["calls"]],
                    [(0, Q, -1, 28), (0, 2 * Q, -1, 28)])
                tel = res["telemetry"]
                self.assertEqual(tel["punch_attempts"], 2)
                self.assertEqual(tel["punch_success"], 0)
                self.assertEqual(tel["punch_failures"], 2)
                self.assertEqual(tel["retry_attempts"], 1)
                self.assertEqual(tel["bytes_punched"], 0)
                self.assertEqual(tel["final_last_punched"], 0)
                self.assertEqual(tel["final_residual_tail"], 2 * Q)
                self.assertEqual(res["stderr"].count("PUNCH_HOLE"), 1)

    def test_data_safety_residual_tail_and_backing_drop(self):
        for policy in POLICIES:
            Q = TOKEN_BYTES[policy]
            covered = 2 * Q + 12345
            size = covered + Q
            punched = (covered // Q) * Q
            tail = covered - punched
            with self.subTest(policy=policy):
                reads = [(0, min(punched, 4096)),
                         (punched, tail),
                         (covered, min(4096, size - covered)),
                         (size - 2048, 2048)]
                res = self._run_fallow(
                    policy=policy, packets=[(0, covered)], size=size,
                    write_pattern=True, telemetry=True, read_ranges=reads)
                self.assertEqual(res["rc"], 0, res["stderr"])
                self.assertEqual(
                    [(c["off"], c["len"], c["rc"]) for c in res["calls"]],
                    [(0, punched, 0)])
                self.assertEqual(res["reads"][(0, min(punched, 4096))],
                                 b"\x00" * min(punched, 4096))
                self.assertEqual(res["reads"][(punched, tail)],
                                 _pattern(punched, tail))
                self.assertEqual(res["reads"][
                    (covered, min(4096, size - covered))],
                    _pattern(covered, min(4096, size - covered)))
                self.assertEqual(res["reads"][(size - 2048, 2048)],
                                 _pattern(size - 2048, 2048))
                self.assertEqual(res["size_after"], size)
                tel = res["telemetry"]
                self.assertEqual(tel["final_limit"], covered)
                self.assertEqual(tel["final_last_punched"], punched)
                self.assertEqual(tel["final_residual_tail"], tail)
                self.assertLess(tail, Q)
                self.assertLessEqual(tail, PAGE - 1 if Q == PAGE else Q - 1)
                self.assertGreaterEqual(
                    res["blocks_before"] - res["blocks_after"], punched)

    def test_base_page_validation_and_default_on_non_4k_page(self):
        fake = 65536
        extra = {"FALLOW_FAKE_PAGESIZE": str(fake)}
        # Explicit 4K is below a 64 KiB base page and must be rejected by
        # the startup base-page validation, before any packet is read.
        res = self._run_fallow(policy="4K", size=65536, telemetry=True,
                               env_extra=extra)
        self.assertNotEqual(res["rc"], 0)
        self.assertIn("not a positive multiple of base page size 65536",
                      res["stderr"])
        self.assertEqual(res["calls"], [])
        self.assertFalse(os.path.exists(res["tel_path"]))
        # Explicit 2M is a multiple of 64 KiB: accepted and aligned.
        Q = 2 * 1024 * 1024
        res = self._run_fallow(policy="2M", packets=[(0, Q)], size=Q,
                               telemetry=True, env_extra=extra)
        self.assertEqual(res["rc"], 0, res["stderr"])
        self.assertEqual([(c["off"], c["len"]) for c in res["calls"]],
                         [(0, Q)])
        self.assertEqual(res["telemetry"]["quantum"], Q)
        self.assertEqual(res["telemetry"]["base_page_size"], fake)
        # Unset default is 8 MiB; 8 MiB is a positive multiple of the fake
        # 64 KiB base page, so it stays 8 MiB and punches one full quantum.
        res = self._run_fallow(policy=None, packets=[(0, DEFAULT_BYTES)],
                               size=DEFAULT_BYTES, telemetry=True,
                               env_extra=extra)
        self.assertEqual(res["rc"], 0, res["stderr"])
        self.assertEqual(res["telemetry"]["quantum"], DEFAULT_BYTES)
        self.assertEqual(res["telemetry"]["base_page_size"], fake)
        self.assertEqual([(c["off"], c["len"]) for c in res["calls"]],
                         [(0, DEFAULT_BYTES)])

    def test_malformed_packet_fails_closed(self):
        Q = TOKEN_BYTES["2M"]
        bad_off = (1 << 63) - 8
        res = self._run_fallow(
            policy="2M", packets=[(bad_off, 16)], size=Q, telemetry=True)
        self.assertNotEqual(res["rc"], 0)
        self.assertIn("malformed PhysPacket", res["stderr"])
        self.assertEqual(res["calls"], [])
        tel = res["telemetry"]
        self.assertEqual(tel["malformed_packets"], 1)
        self.assertEqual(tel["exit_clean"], 0)
        self.assertEqual(tel["punch_success"], 0)
        self.assertEqual(tel["final_limit"], 0)
        # Truncated trailing bytes after a valid packet: the valid prefix may
        # be punched safely, then the truncated tail fails closed without an
        # unsafe punch beyond the valid ack.
        res = self._run_fallow(
            policy="2M", packets=[(0, Q)], size=2 * Q, telemetry=True,
            trailing_bytes=b"\x01\x02\x03\x04\x05\x06\x07")
        self.assertNotEqual(res["rc"], 0)
        self.assertIn("truncated trailing", res["stderr"])
        self.assertEqual([(c["off"], c["len"]) for c in res["calls"]],
                         [(0, Q)])
        tel = res["telemetry"]
        self.assertEqual(tel["malformed_packets"], 1)
        self.assertEqual(tel["exit_clean"], 0)
        self.assertEqual(tel["final_limit"], Q)
        self.assertEqual(tel["final_last_punched"], Q)

    def test_telemetry_off_creates_no_file(self):
        Q = TOKEN_BYTES["2M"]
        res = self._run_fallow(policy="2M", packets=[(0, Q)], size=Q,
                               telemetry=False)
        self.assertEqual(res["rc"], 0, res["stderr"])
        self.assertEqual([(c["off"], c["len"]) for c in res["calls"]],
                         [(0, Q)])
        self.assertFalse(os.path.exists(res["tel_path"]))


@unittest.skipUnless(SUBSTRATE.exists(), "libforkrun_python.so not built")
class TestFallowEndToEnd(unittest.TestCase):
    def test_policy_exactness_and_telemetry(self):
        sys.path.insert(0, str(REPO / "python"))
        import forkrun
        data = b"".join(b"l%08d\n" % i for i in range(2_100_000))
        self.assertEqual(len(data), 21_000_000)
        with tempfile.TemporaryDirectory(prefix="fallow-e2e-") as tmp:
            src = os.path.join(tmp, "input.txt")
            with open(src, "wb") as fh:
                fh.write(data)
            old = {k: os.environ.get(k) for k in (
                "FORKRUN_FALLOW_QUANTUM", "FORKRUN_FALLOW_TELEMETRY",
                "FORKRUN_NUMA_INGEST_REPORT")}
            try:
                for policy in (None,) + POLICIES:
                    label = "unset" if policy is None else policy
                    Q = DEFAULT_BYTES if policy is None else TOKEN_BYTES[policy]
                    tel = os.path.join(tmp, f"tel-{label}.json")
                    rep = os.path.join(tmp, f"rep-{label}.json")
                    if policy is None:
                        os.environ.pop("FORKRUN_FALLOW_QUANTUM", None)
                    else:
                        os.environ["FORKRUN_FALLOW_QUANTUM"] = policy
                    os.environ["FORKRUN_FALLOW_TELEMETRY"] = tel
                    os.environ["FORKRUN_NUMA_INGEST_REPORT"] = rep
                    out = forkrun.map(
                        lambda b: bytes(b.data), src, nodes="@2", workers=4,
                        order="index", dpl=True, dpl_q="2097152")
                    got = b"".join(bytes(x) for x in out)
                    with self.subTest(policy=label):
                        self.assertEqual(got, data)
                        with open(rep) as rf:
                            report = json.load(rf)
                        self.assertEqual(report.get("failed"), 0)
                        self.assertEqual(report.get("total_materialized"),
                                         len(data))
                        with open(tel) as tf:
                            td = json.load(tf)
                        self.assertEqual(td["schema"],
                                         "forkrun_fallow_phys_telemetry_v1")
                        self.assertEqual(td["quantum"], Q)
                        self.assertEqual(td["base_page_size"], PAGE)
                        self.assertEqual(td["punch_failures"], 0)
                        self.assertEqual(td["exit_clean"], 1)
                        self.assertGreater(td["punch_success"], 0)
                        self.assertEqual(td["final_limit"], len(data))
                        self.assertEqual(td["final_last_punched"],
                                         (len(data) // Q) * Q)
                        self.assertEqual(td["final_residual_tail"],
                                         len(data) % Q)
            finally:
                for k, v in old.items():
                    if v is None:
                        os.environ.pop(k, None)
                    else:
                        os.environ[k] = v


@unittest.skipUnless(SUBSTRATE.exists() and FRUN.exists(),
                     "substrate/frun.bash not present")
class TestFallowBashFrontend(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="fallow-bash-")
        line = b"line-%010d\n" % 0
        n = (DEFAULT_BYTES + 3 * PAGE) // len(line) + 1
        cls.data = b"".join(b"line-%010d\n" % i for i in range(n))
        assert len(cls.data) > DEFAULT_BYTES
        cls.src = os.path.join(cls.tmp, "in.bin")
        with open(cls.src, "wb") as fh:
            fh.write(cls.data)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _run_bash(self, policy):
        label = "unset" if policy is None else policy
        report = os.path.join(self.tmp, f"report-{label}.json")
        tel = os.path.join(self.tmp, f"telemetry-{label}.json")
        for path in (report, tel):
            try:
                os.unlink(path)
            except OSError:
                pass
        env = dict(os.environ)
        for key in ("FORKRUN_FALLOW_QUANTUM", "FORKRUN_FALLOW_TELEMETRY",
                    "FORKRUN_NUMA_BLIND"):
            env.pop(key, None)
        env["FORKRUN_NUMA_INGEST"] = "distributed-pwrite-lazy"
        env["FORKRUN_NUMA_INGEST_CLAIM"] = "2097152"
        env["FORKRUN_NUMA_INGEST_REPORT"] = report
        env["FORKRUN_FALLOW_TELEMETRY"] = tel
        if policy is not None:
            env["FORKRUN_FALLOW_QUANTUM"] = policy
        chk = os.path.join(self.tmp, f"checkpoint-{label}")
        cmd = (". ./frun.bash; "
               f"frun --checkpoint-file {shlex.quote(chk)} "
               f"--nodes=@2 -k -j 4 -s cat < {shlex.quote(self.src)}")
        proc = subprocess.Popen(
            ["bash", "-c", cmd], cwd=str(REPO), env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            start_new_session=True)
        try:
            out, err = proc.communicate(timeout=180)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, 9)
            proc.communicate()
            self.fail(f"Bash fallow run timed out: {cmd}")
        rep = None
        if os.path.exists(report):
            with open(report) as fh:
                rep = json.load(fh)
        td = None
        if os.path.exists(tel):
            with open(tel) as fh:
                td = json.load(fh)
        return proc.returncode, out, err, rep, td

    def test_bash_default_and_all_explicit_overrides(self):
        for policy in (None, "4K", "2M", "4M", "8M"):
            label = "unset" if policy is None else policy
            Q = DEFAULT_BYTES if policy is None else TOKEN_BYTES[policy]
            with self.subTest(policy=label):
                rc, out, err, rep, td = self._run_bash(policy)
                self.assertEqual(
                    rc, 0,
                    "stderr tail: " + err[-2000:].decode("utf-8", "replace"))
                self.assertEqual(out, self.data)
                self.assertIsNotNone(rep, "DPL report missing")
                self.assertEqual(rep["failed"], 0)
                self.assertEqual(rep["total_materialized"], len(self.data))
                self.assertIsNotNone(td, "Fallow telemetry missing")
                self.assertEqual(td["schema"],
                                 "forkrun_fallow_phys_telemetry_v1")
                self.assertEqual(td["quantum"], Q)
                self.assertEqual(td["base_page_size"], PAGE)
                self.assertEqual(td["punch_failures"], 0)
                self.assertEqual(td["exit_clean"], 1)
                self.assertGreater(td["punch_success"], 0)
                self.assertEqual(td["final_limit"], len(self.data))
                self.assertEqual(td["final_last_punched"],
                                 (len(self.data) // Q) * Q)
                self.assertEqual(td["final_residual_tail"],
                                 len(self.data) % Q)
                self.assertEqual(td["bytes_punched"],
                                 (len(self.data) // Q) * Q)

    def test_bash_invalid_quantum_rejected(self):
        rc, out, err, rep, td = self._run_bash("2MB")
        self.assertNotEqual(rc, 0)
        self.assertEqual(out, b"")
        self.assertIn(b"invalid FORKRUN_FALLOW_QUANTUM=2MB", err)
        self.assertIsNone(td)


if __name__ == "__main__":
    unittest.main()
