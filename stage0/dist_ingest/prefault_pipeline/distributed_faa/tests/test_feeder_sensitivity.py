#!/usr/bin/env python3
"""WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-FEEDER-SENSITIVITY-CORRECTION-1
Feeder-granularity propagation + validation. Baseline driver UNCHANGED;
proves requested producer write size reaches + is executed + reported + validated."""
import json, os, shutil, subprocess, sys, tempfile, unittest

HERE = os.path.dirname(os.path.abspath(__file__)); PKG = os.path.dirname(HERE)
BENCH = os.path.join(PKG, "benchmarks"); sys.path.insert(0, BENCH)
import distributed_faa_bench as B  # noqa

BASE_PKG = os.path.dirname(PKG)
BASE_BIN = os.path.join(BASE_PKG, "prefault_pipeline")
BASE_DRIVER = os.path.join(BASE_PKG, "benchmarks", "prefault_bench.py")

def build_baseline():
    subprocess.run(["make", "-C", BASE_PKG], capture_output=True)
    return BASE_BIN

def synth_feeder(total, csize, broken=0, omit=()):
    csize = max(1, csize); n = max(1, (total + csize - 1) // csize); per = []
    off = 0
    for i in range(n):
        b = min(csize, total - off); per.append({"write_len": b, "broken_pipe": False}); off += b
    f = {"total_bytes": total, "num_chunks": n, "broken_pipe_count": broken,
         "continuous_chunk_size": csize, "intended_sleep_ns": 0, "actual_sleep_ns": 0, "chunk_generation_ns": 0,
         "write_flush_elapsed_ns": 0, "total_feeder_ns": 0, "per_chunk": per}
    for k in omit: f.pop(k, None)
    return f

def synth_result(total):
    return {"rc": 0, "failed": False, "total_received": total, "total_copied": total, "total_materialized": total,
            "total_published": total, "total_consumed": total, "slots_quarantined": 0, "integrity_mode": "diagnostic",
            "byte_integrity_checks": 0, "checksums_enabled": 0, "consumed_stream_checksum_enabled": 0,
            "num_slots": 1, "slot_size": total or 1, "total_reserved_capacity": total or 1, "layout": "numa_sharded",
            "numa_mbind_calls": 0, "numa_set_mempolicy_calls": 1, "missing_claims": 0, "overlap_claims": 0, "duplicate_claims": 0, "out_of_range_claims": 0, "invalid_slots": 0}


class TestBaselineRunValidFeeder(unittest.TestCase):
    TOTAL = 4 * 1024 * 1024
    def _r(self, feeder, csize=262144, omit_run_csize=False, total=None):
        total = self.TOTAL if total is None else total
        run = {"returncode": 0, "mode": "lazy", "feeder": feeder, "result": synth_result(total)}
        if not omit_run_csize: run["continuous_chunk_size"] = csize
        return run

    def test_256k_baseline_uses_256k_writes(self):
        r = self._r(synth_feeder(self.TOTAL, 262144), csize=262144)
        self.assertTrue(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))

    def test_4m_baseline_uses_4m_writes(self):
        r = self._r(synth_feeder(self.TOTAL, 4 * 1024 * 1024), csize=4 * 1024 * 1024)
        self.assertTrue(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=4 * 1024 * 1024))

    def test_mismatched_feeder_size_invalidates(self):
        r = self._r(synth_feeder(self.TOTAL, 4 * 1024 * 1024), csize=4 * 1024 * 1024)
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))

    def test_missing_feeder_size_metadata_invalidates(self):
        # missing run-level AND feeder-level chunk size
        r = self._r(synth_feeder(self.TOTAL, 262144, omit=("continuous_chunk_size",)), omit_run_csize=True)
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))

    def test_missing_broken_pipe_counter_invalidates(self):
        r = self._r(synth_feeder(self.TOTAL, 262144, omit=("broken_pipe_count",)))
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))

    def test_missing_total_bytes_not_substituted(self):
        r = self._r(synth_feeder(self.TOTAL, 262144, omit=("total_bytes",)))
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))

    def test_broken_pipe_invalidates(self):
        r = self._r(synth_feeder(self.TOTAL, 262144, broken=1))
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))

    def test_short_input_invalidates(self):
        r = self._r(synth_feeder(self.TOTAL - 1, 262144), total=self.TOTAL - 1)
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))


class TestDistributedRunValidFeeder(unittest.TestCase):
    TOTAL = 262144
    def test_distributed_requires_matching_chunk_size(self):
        r = {"returncode": 0, "result": synth_result(self.TOTAL), "feeder": synth_feeder(self.TOTAL, 262144)}
        r["result"].update({"numa_set_mempolicy_calls": 1, "numa_mbind_calls": 0, "slots_free": 1, "num_slots": 1, "slots_quarantined": 0, "per_node": [], "integrity_mode": "diagnostic"})
        self.assertTrue(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))
        self.assertFalse(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=4 * 1024 * 1024))

    def test_distributed_missing_chunk_metadata_invalidates(self):
        f = synth_feeder(self.TOTAL, 262144); f.pop("continuous_chunk_size")
        r = {"returncode": 0, "result": synth_result(self.TOTAL), "feeder": f}
        r["result"].update({"numa_set_mempolicy_calls": 1, "numa_mbind_calls": 0, "slots_free": 1, "num_slots": 1, "slots_quarantined": 0, "per_node": [], "integrity_mode": "diagnostic"})
        self.assertFalse(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))


class TestBaselineDriverPropagation(unittest.TestCase):
    """Real run: prove baseline driver received + executed requested producer write size."""
    @classmethod
    def setUpClass(cls): cls.bin = build_baseline()

    def _run_cell(self, csize, q=262144):
        out = tempfile.mkdtemp(); self.addCleanup(shutil.rmtree, out, ignore_errors=True)
        cfg = {"nodes": "0", "integrity": "diagnostic", "continuous_chunk_size": csize, "burst_size": 262144, "gap": 0.0, "seed": 1}
        b = B.run_baseline_cell(BASE_DRIVER, self.bin, "lazy", q, cfg, 4 * 1024 * 1024, "continuous", out, 1, 120)
        return b

    def test_baseline_256k_cell_receives_and_executes_256k(self):
        b = self._run_cell(262144); runs = b["runs"]; self.assertTrue(runs, b)
        r = runs[0]; self.assertEqual(r.get("continuous_chunk_size"), 262144)
        feeder = r.get("feeder") or {}; self.assertEqual(feeder.get("broken_pipe_count"), 0); self.assertEqual(feeder.get("total_bytes"), 4 * 1024 * 1024)
        # actual producer writes: full chunks == 256KiB (only last may be shorter)
        per = feeder.get("per_chunk", []); self.assertTrue(per); self.assertEqual(len(per), 16)   # 4MiB / 256KiB
        self.assertIn("--continuous-chunk-size", b["cmd_str"]); self.assertIn("262144", b["cmd_str"])

    def test_baseline_4m_sensitivity_cell_receives_and_executes_4m(self):
        b = self._run_cell(4 * 1024 * 1024); runs = b["runs"]; self.assertTrue(runs, b)
        r = runs[0]; self.assertEqual(r.get("continuous_chunk_size"), 4 * 1024 * 1024)
        self.assertIn("--continuous-chunk-size", b["cmd_str"]); self.assertIn("4194304", b["cmd_str"])
        # 4MiB writes on 4MiB total => a single full-chunk write
        feeder = r.get("feeder") or {}; self.assertEqual(feeder.get("num_chunks"), 1); self.assertEqual(feeder.get("total_bytes"), 4 * 1024 * 1024); self.assertEqual(feeder.get("broken_pipe_count"), 0)

    def test_distributed_and_baseline_agree_on_requested_granularity(self):
        csize = 4 * 1024 * 1024; total = 4 * 1024 * 1024
        # distributed path chunking
        chunks = B.schedule_chunks(total, "continuous", 262144, 0.0, __import__("random").Random(1), csize)
        self.assertEqual([b for b, _ in chunks], [csize])   # distributed feeds one 4MiB write
        # baseline receives same requested value
        b = self._run_cell(csize); self.assertEqual(b["runs"][0].get("continuous_chunk_size"), csize)
        self.assertIn(str(csize), b["cmd_str"])

if __name__ == "__main__": unittest.main()


class TestActualWriteValidation(unittest.TestCase):
    TOTAL = 4 * 1024 * 1024
    def _per(self, lens): return [{"write_len": n, "broken_pipe": False} for n in lens]

    def test_requested_4m_but_actual_sixteen_256k_invalid(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": 4 * 1024 * 1024,
             "per_chunk": self._per([262144] * 16)}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 4 * 1024 * 1024)
        self.assertFalse(ok)
        # and full baseline_run_valid invalid
        r = {"returncode": 0, "continuous_chunk_size": 4 * 1024 * 1024, "schedule": "continuous", "feeder": f, "result": synth_result(self.TOTAL)}
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=4 * 1024 * 1024))

    def test_requested_256k_but_actual_one_4m_invalid(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 1, "broken_pipe_count": 0, "continuous_chunk_size": 262144,
             "per_chunk": self._per([self.TOTAL])}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 262144)
        self.assertFalse(ok)
        r = {"returncode": 0, "continuous_chunk_size": 262144, "schedule": "continuous", "feeder": f, "result": synth_result(self.TOTAL)}
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144))

    def test_correct_256k_passes(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": 262144, "per_chunk": self._per([262144] * 16)}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 262144); self.assertTrue(ok)

    def test_correct_4m_passes(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 1, "broken_pipe_count": 0, "continuous_chunk_size": self.TOTAL, "per_chunk": self._per([self.TOTAL])}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, self.TOTAL); self.assertTrue(ok)

    def test_final_partial_write(self):
        total = 4 * 1024 * 1024 + 100; C = 262144; n = (total + C - 1) // C; lens = [C] * (n - 1) + [total - C * (n - 1)]
        f = {"total_bytes": total, "num_chunks": n, "broken_pipe_count": 0, "continuous_chunk_size": C, "per_chunk": self._per(lens)}
        ok, _ = B.actual_write_validation(f, "continuous", total, C); self.assertTrue(ok)

    def test_missing_per_write_evidence_fails(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": 262144, "per_chunk": []}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 262144); self.assertFalse(ok)

    def test_incomplete_per_write_evidence_fails(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": 262144, "per_chunk": self._per([262144] * 15)}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 262144); self.assertFalse(ok)

    def test_inconsistent_per_write_lengths_fail(self):
        lens = [262144] * 15 + [999]; f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": 262144, "per_chunk": self._per(lens)}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 262144); self.assertFalse(ok)

    def test_baseline_without_per_write_lengths_uses_unambiguous_structure(self):
        # protected baseline does not record individual write lengths; derive only when unambiguous
        f = {"total_bytes": self.TOTAL, "num_chunks": 1, "broken_pipe_count": 0, "continuous_chunk_size": self.TOTAL, "per_chunk": [{"broken_pipe": False}]}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, self.TOTAL); self.assertTrue(ok)

    def test_non_continuous_schedule_uses_actual_sequence(self):
        # burst-gap: validate against schedule's actual expected write sequence
        f = {"total_bytes": self.TOTAL, "num_chunks": None, "broken_pipe_count": 0}
        chunks = B.schedule_chunks(self.TOTAL, "burst-gap", 262144, 0.0, __import__("random").Random(1), 262144)
        n = len(chunks); lens = [b for b, _ in chunks]
        f["num_chunks"] = n; f["per_chunk"] = self._per(lens)
        ok, _ = B.actual_write_validation(f, "burst-gap", self.TOTAL, 262144, burst_size=262144); self.assertTrue(ok)


class TestCampaignValidationPath(unittest.TestCase):
    """at least one test exercises complete campaign validation path"""
    def test_local_smoke_campaign_all_valid(self):
        import subprocess, tempfile, os
        out = tempfile.mkdtemp(); self.addCleanup(shutil.rmtree, out, ignore_errors=True)
        binp = os.path.join(PKG, "distributed_faa")
        subprocess.run(["make", "-C", PKG], capture_output=True)
        rc = subprocess.run([sys.executable, os.path.join(BENCH, "distributed_faa_bench.py"), "--bin", binp, "--out", out,
                             "--profile", "local-smoke", "--nodes", "0,1", "--input-size", "131072"], capture_output=True, text=True, timeout=300).returncode
        self.assertEqual(rc, 0)
        mani = json.load(open(os.path.join(out, "matrix_manifest.json"))); self.assertTrue(mani["summary"]["all_valid"]); self.assertEqual(mani["summary"]["valid"], mani["summary"]["expected"])
