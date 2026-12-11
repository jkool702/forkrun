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
        b = min(csize, total - off); per.append({"write_len": b, "broken_pipe": False, "intended_gap_ns": 0}); off += b
    f = {"total_bytes": total, "num_chunks": n, "broken_pipe_count": broken,
         "continuous_chunk_size": csize, "intended_sleep_ns": 0, "actual_sleep_ns": 0, "chunk_generation_ns": 0,
         "write_flush_elapsed_ns": 0, "total_feeder_ns": 0, "schedule": "continuous", "burst_size": None, "gap": None, "rng_seed": None, "per_chunk": per}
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
        run = {"returncode": 0, "mode": "lazy", "feeder": feeder, "result": synth_result(total), "schedule": "continuous", "rep": 0}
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
        self.assertTrue(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144, schedule="continuous"))
        self.assertFalse(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=4 * 1024 * 1024, schedule="continuous"))

    def test_distributed_missing_chunk_metadata_invalidates(self):
        f = synth_feeder(self.TOTAL, 262144); f.pop("continuous_chunk_size")
        r = {"returncode": 0, "result": synth_result(self.TOTAL), "feeder": f}
        r["result"].update({"numa_set_mempolicy_calls": 1, "numa_mbind_calls": 0, "slots_free": 1, "num_slots": 1, "slots_quarantined": 0, "per_node": [], "integrity_mode": "diagnostic"})
        self.assertFalse(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=262144, schedule="continuous"))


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
    def _per(self, lens): return [{"write_len": n, "broken_pipe": False, "intended_gap_ns": 0} for n in lens]

    def test_requested_4m_but_actual_sixteen_256k_invalid(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": 4 * 1024 * 1024,
             "per_chunk": self._per([262144] * 16)}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 4 * 1024 * 1024)
        self.assertFalse(ok)
        # and full baseline_run_valid invalid
        r = {"returncode": 0, "continuous_chunk_size": 4 * 1024 * 1024, "schedule": "continuous", "rep": 0, "feeder": f, "result": synth_result(self.TOTAL)}
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=4 * 1024 * 1024))

    def test_requested_256k_but_actual_one_4m_invalid(self):
        f = {"total_bytes": self.TOTAL, "num_chunks": 1, "broken_pipe_count": 0, "continuous_chunk_size": 262144,
             "per_chunk": self._per([self.TOTAL])}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, 262144)
        self.assertFalse(ok)
        r = {"returncode": 0, "continuous_chunk_size": 262144, "schedule": "continuous", "rep": 0, "feeder": f, "result": synth_result(self.TOTAL)}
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
        f = {"total_bytes": self.TOTAL, "num_chunks": 1, "broken_pipe_count": 0, "continuous_chunk_size": self.TOTAL, "per_chunk": [{"broken_pipe": False, "intended_gap_ns": 0}]}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, self.TOTAL, baseline_unobserved_writes=True); self.assertTrue(ok)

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


def _mk_sched_feeder(schedule, total, csize, burst, gap, seed, corrupt=None, omit=(), partial=False):
    import random as _r
    chunks = B.schedule_chunks(total, schedule, burst, gap, _r.Random(seed), csize); lens = [b for b, _ in chunks]
    if corrupt is not None: lens = list(lens); lens[corrupt[0]] = corrupt[1]
    per = [{"write_len": lens[i], "broken_pipe": False, "intended_gap_ns": int(chunks[i][1] * 1e9)} for i in range(len(chunks))]
    if partial and len(per) > 1: per[1] = {k: v for k, v in per[1].items() if k != "write_len"}   # partial evidence
    f = {"total_bytes": total, "num_chunks": len(lens), "broken_pipe_count": 0, "continuous_chunk_size": csize,
         "schedule": schedule, "burst_size": burst, "gap": gap, "rng_seed": seed, "per_chunk": per}
    for k in omit: f.pop(k, None)
    return f, lens

def _sched_result(total):
    r = synth_result(total); r.update({"numa_set_mempolicy_calls": 1, "numa_mbind_calls": 0, "slots_free": 1, "num_slots": 1, "slots_quarantined": 0, "per_node": [], "integrity_mode": "diagnostic"}); return r

class TestScheduleSensitivityValidation(unittest.TestCase):
    TOTAL = 4 * 1024 * 1024; C = 262144
    def _nv(self, feeder, sched, burst=262144, gap=0.0, seed=1234, sched_arg=None, burst_arg=None, gap_arg=None, seed_arg=None, csize=None, total=None):
        total = self.TOTAL if total is None else total; r = {"returncode": 0, "result": _sched_result(total), "feeder": feeder}
        return B.new_run_valid(r, requested_total=total, requested_chunk_size=csize or feeder.get("continuous_chunk_size") or self.C,
                               schedule=sched_arg if sched_arg is not None else sched, burst_size=burst_arg if burst_arg is not None else burst,
                               gap=gap_arg if gap_arg is not None else gap, rng_seed=seed_arg if seed_arg is not None else seed)

    def test_distributed_continuous_correct_pass_incorrect_fail(self):
        f, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234); self.assertTrue(self._nv(f, "continuous", seed=1234))
        f2, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234, corrupt=(0, 999)); self.assertFalse(self._nv(f2, "continuous", seed=1234))

    def test_distributed_burst_gap_actual_pass_changed_fail(self):
        f, _ = _mk_sched_feeder("burst-gap", self.TOTAL, self.C, self.C, 0.001, 1234); self.assertTrue(self._nv(f, "burst-gap", burst=self.C, gap=0.001, seed=1234))
        f2, _ = _mk_sched_feeder("burst-gap", self.TOTAL, self.C, self.C, 0.001, 1234, corrupt=(1, 999)); self.assertFalse(self._nv(f2, "burst-gap", burst=self.C, gap=0.001, seed=1234))
        # changed burst changes write sequence -> fails
        self.assertFalse(self._nv(f, "burst-gap", burst=self.C, gap=0.001, seed=1234, burst_arg=self.C * 2))

    def test_distributed_bursty_variable_correct_seeded_pass_different_seed_fail(self):
        f, _ = _mk_sched_feeder("bursty-variable", self.TOTAL, self.C, self.C, 0.001, 1234); self.assertTrue(self._nv(f, "bursty-variable", burst=self.C, gap=0.001, seed=1234))
        self.assertFalse(self._nv(f, "bursty-variable", burst=self.C, gap=0.001, seed=999))   # different seed
        f2, _ = _mk_sched_feeder("bursty-variable", self.TOTAL, self.C, self.C, 0.001, 1234, corrupt=(0, 1)); self.assertFalse(self._nv(f2, "bursty-variable", burst=self.C, gap=0.001, seed=1234))

    def test_missing_schedule_metadata_fails_closed(self):
        f, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234, omit=("schedule",)); self.assertFalse(self._nv(f, "continuous", sched_arg="continuous", seed=1234))
        self.assertFalse(self._nv(f, "continuous", sched_arg=None, seed=1234))  # schedule required from record
        f2, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234); self.assertFalse(B.new_run_valid({"returncode": 0, "result": _sched_result(self.TOTAL), "feeder": f2}, requested_total=self.TOTAL, requested_chunk_size=self.C, schedule=None))

    def test_missing_burst_seed_metadata_fails_closed(self):
        f, _ = _mk_sched_feeder("burst-gap", self.TOTAL, self.C, self.C, 0.001, 1234, omit=("burst_size",)); self.assertFalse(self._nv(f, "burst-gap", burst=self.C, gap=0.001, seed=1234))
        f, _ = _mk_sched_feeder("bursty-variable", self.TOTAL, self.C, self.C, 0.001, 1234, omit=("rng_seed",)); self.assertFalse(self._nv(f, "bursty-variable", burst=self.C, gap=0.001, seed=1234))
        f, _ = _mk_sched_feeder("burst-gap", self.TOTAL, self.C, self.C, 0.001, 1234, omit=("gap",)); self.assertFalse(self._nv(f, "burst-gap", burst=self.C, gap=0.001, seed=1234))

    def test_baseline_continuous_structural_fallback_valid(self):
        per = [{"broken_pipe": False, "intended_gap_ns": 0} for _ in range(16)]; f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": self.C, "schedule": "continuous", "per_chunk": per}
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, self.C, baseline_unobserved_writes=True); self.assertTrue(ok)

    def test_baseline_noncontinuous_structural_or_skip(self):
        # protected baseline no per-write lengths; structural derivation for burst-gap via num_chunks + schedule; not accepted merely because configured matches
        per = [{"broken_pipe": False, "intended_gap_ns": int(0.0 * 1e9)}]; f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": self.C, "schedule": "burst-gap", "burst_size": self.C, "gap": 0.0, "rng_seed": 1234, "per_chunk": per * 16}
        ok, _ = B.actual_write_validation(f, "burst-gap", self.TOTAL, self.C, burst_size=self.C, gap=0.0, rng_seed=1234, baseline_unobserved_writes=True)
        self.assertTrue(ok)   # structural; num_chunks==expected; no per-write claim

    def test_partial_write_len_evidence_fails(self):
        f, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234, partial=True); self.assertFalse(self._nv(f, "continuous", seed=1234))
        # partial not conflated with baseline genuinely-absent
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, self.C, baseline_unobserved_writes=True); self.assertFalse(ok)

    def test_malformed_write_len_fails(self):
        f, lens = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234); f["per_chunk"][0]["write_len"] = -5; self.assertFalse(self._nv(f, "continuous", seed=1234))
        f, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234); f["per_chunk"][0]["write_len"] = 0; self.assertFalse(self._nv(f, "continuous", seed=1234))

    def test_reduced_mixed_campaign_noncontinuous_accurate_nonzero(self):
        import subprocess, tempfile, os
        out = tempfile.mkdtemp(); self.addCleanup(shutil.rmtree, out, ignore_errors=True); binp = os.path.join(PKG, "distributed_faa"); subprocess.run(["make", "-C", PKG], capture_output=True)
        rc = subprocess.run([sys.executable, os.path.join(BENCH, "distributed_faa_bench.py"), "--bin", binp, "--out", out, "--profile", "local-smoke",
                             "--nodes", "0,1", "--input-size", "131072", "--schedule", "burst-gap,continuous"], capture_output=True, text=True, timeout=300).returncode
        mani = json.load(open(os.path.join(out, "matrix_manifest.json"))); s = mani["summary"]
        self.assertEqual(s["actual"], s["expected"]); self.assertTrue(s["all_valid"]); self.assertEqual(rc, 0)
        # invalid variant -> nonzero + accurate summary
        wrapper = os.path.join(out, "failbin.sh"); open(wrapper, "w").write("#!/bin/sh\nexec %s --seam read \"$@\"\n" % binp); os.chmod(wrapper, 0o755)
        rc2 = subprocess.run([sys.executable, os.path.join(BENCH, "distributed_faa_bench.py"), "--bin", wrapper, "--out", out + "/c", "--profile", "local-smoke",
                              "--nodes", "0,1", "--input-size", "131072", "--schedule", "burst-gap,continuous"], capture_output=True, text=True, timeout=300).returncode
        self.assertNotEqual(rc2, 0); mani2 = json.load(open(os.path.join(out, "c", "matrix_manifest.json"))); self.assertFalse(mani2["summary"]["all_valid"]); self.assertGreater(mani2["summary"]["invalid"], 0); self.assertEqual(mani2["summary"]["actual"], mani2["summary"]["expected"])


class TestGapValidationAndPairing(unittest.TestCase):
    TOTAL = 4 * 1024 * 1024; C = 262144
    def test_altered_gap_rejected_distributed(self):
        f, _ = _mk_sched_feeder("burst-gap", self.TOTAL, self.C, self.C, 0.001, 1234)
        r = {"returncode": 0, "result": _sched_result(self.TOTAL), "feeder": f}
        ok = B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=self.C, schedule="burst-gap", burst_size=self.C, gap=0.001, rng_seed=1234)
        self.assertTrue(ok)
        # recorded intended_gap_ns altered vs explicit gap
        f2, _ = _mk_sched_feeder("burst-gap", self.TOTAL, self.C, self.C, 0.001, 1234); 
        for c in f2["per_chunk"]: c["intended_gap_ns"] = 9000
        r2 = {"returncode": 0, "result": _sched_result(self.TOTAL), "feeder": f2}
        self.assertFalse(B.new_run_valid(r2, requested_total=self.TOTAL, requested_chunk_size=self.C, schedule="burst-gap", burst_size=self.C, gap=0.001, rng_seed=1234))
        # explicit gap mismatches recorded schedule
        self.assertFalse(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=self.C, schedule="burst-gap", burst_size=self.C, gap=0.009, rng_seed=1234))

    def test_altered_gap_rejected_baseline(self):
        per = [{"broken_pipe": False, "intended_gap_ns": 9000}] * 16
        f = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": self.C, "schedule": "burst-gap", "burst_size": self.C, "gap": 0.001, "rng_seed": 1234, "per_chunk": per}
        ok, _ = B.actual_write_validation(f, "burst-gap", self.TOTAL, self.C, burst_size=self.C, gap=0.001, rng_seed=1234, baseline_unobserved_writes=True)
        self.assertFalse(ok)   # intended_gap_ns sequence != expected schedule

    def test_bursty_variable_two_repetitions_paired_seed(self):
        # distributed rep uses seed+rep; baseline outer rep paired seed=args.seed+rep
        for rep in (0, 1):
            seed = 1234 + rep
            f, _ = _mk_sched_feeder("bursty-variable", self.TOTAL, self.C, self.C, 0.001, seed); r = {"returncode": 0, "result": _sched_result(self.TOTAL), "feeder": f}
            self.assertTrue(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=self.C, schedule="bursty-variable", burst_size=self.C, gap=0.001, rng_seed=seed))
            self.assertFalse(B.new_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=self.C, schedule="bursty-variable", burst_size=self.C, gap=0.001, rng_seed=seed + 1))

    def test_baseline_pairs_seed_with_outer_repetition(self):
        import subprocess, os
        base_pkg = os.path.dirname(PKG); subprocess.run(["make", "-C", base_pkg], capture_output=True)
        out = tempfile.mkdtemp(); self.addCleanup(shutil.rmtree, out, ignore_errors=True)
        cfg = {"nodes": "0", "integrity": "diagnostic", "continuous_chunk_size": self.C, "burst_size": self.C, "gap": 0.001, "seed": 1234 + 1}   # args.seed + outer rep
        b = B.run_baseline_cell(os.path.join(base_pkg, "benchmarks", "prefault_bench.py"), os.path.join(base_pkg, "prefault_pipeline"), "lazy", self.C, cfg, self.TOTAL, "bursty-variable", out, 1, 120)
        self.assertIn("--seed 1235", b["cmd_str"])   # paired with distributed rng_seed=args.seed+rep
        r = b["runs"][0]; self.assertEqual(r.get("schedule"), "bursty-variable"); self.assertEqual(r.get("rep"), 0)
        ok = B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=self.C, burst_size=self.C, gap=0.001, rng_seed=1235)
        self.assertTrue(ok, r)
        self.assertFalse(B.baseline_run_valid(r, requested_total=self.TOTAL, requested_chunk_size=self.C, burst_size=self.C, gap=0.001, rng_seed=1234))

    def test_bursty_variable_reduced_campaign_two_reps(self):
        import subprocess, os
        out = tempfile.mkdtemp(); self.addCleanup(shutil.rmtree, out, ignore_errors=True); binp = os.path.join(PKG, "distributed_faa"); subprocess.run(["make", "-C", PKG], capture_output=True)
        rc = subprocess.run([sys.executable, os.path.join(BENCH, "distributed_faa_bench.py"), "--bin", binp, "--out", out, "--profile", "local-smoke", "--nodes", "0,1", "--input-size", "131072", "--schedule", "bursty-variable", "--reps", "2"], capture_output=True, text=True, timeout=300).returncode
        mani = json.load(open(os.path.join(out, "matrix_manifest.json"))); s = mani["summary"]
        self.assertEqual(rc, 0, s); self.assertTrue(s["all_valid"]); self.assertEqual(s["actual"], s["expected"]); self.assertGreaterEqual(s["actual"], 50 * 2)   # 50 cells x 2 reps

    def test_partial_malformed_write_len_not_treated_as_absent(self):
        f, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234); f["per_chunk"][0]["write_len"] = "262144"   # present but string
        ok, _ = B.actual_write_validation(f, "continuous", self.TOTAL, self.C, baseline_unobserved_writes=True); self.assertFalse(ok)   # not baseline-absent fallback
        f2, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234); f2["per_chunk"][0]["write_len"] = True; ok, _ = B.actual_write_validation(f2, "continuous", self.TOTAL, self.C, baseline_unobserved_writes=True); self.assertFalse(ok)  # bool rejected
        f3, _ = _mk_sched_feeder("continuous", self.TOTAL, self.C, 262144, 0.0, 1234); f3["per_chunk"][0]["write_len"] = 262144.0; ok, _ = B.actual_write_validation(f3, "continuous", self.TOTAL, self.C, baseline_unobserved_writes=True); self.assertFalse(ok)  # float rejected
        # genuinely absent (all) -> baseline structural fallback allowed
        per = [{"broken_pipe": False, "intended_gap_ns": 0} for _ in range(16)]; f4 = {"total_bytes": self.TOTAL, "num_chunks": 16, "broken_pipe_count": 0, "continuous_chunk_size": self.C, "schedule": "continuous", "per_chunk": per}
        ok, _ = B.actual_write_validation(f4, "continuous", self.TOTAL, self.C, baseline_unobserved_writes=True); self.assertTrue(ok)


class TestPhase1GapAndRawArtifacts(unittest.TestCase):
    TOTAL = 4 * 1024 * 1024; C = 262144
    def _sched(self, schedule, **kw):
        f, _ = _mk_sched_feeder(schedule, self.TOTAL, self.C, kw.pop("burst", self.C), kw.pop("gap", 0.001), kw.pop("seed", 1234), **kw); return f
    def _nv(self, f, schedule, burst, gap, seed):
        return B.new_run_valid({"returncode": 0, "result": _sched_result(self.TOTAL), "feeder": f}, requested_total=self.TOTAL, requested_chunk_size=self.C, schedule=schedule, burst_size=burst, gap=gap, rng_seed=seed)

    def test_all_gap_fields_absent_fails(self):
        f = self._sched("continuous"); 
        for c in f["per_chunk"]: c.pop("intended_gap_ns", None)
        self.assertFalse(self._nv(f, "continuous", self.C, 0.0, 1234))

    def test_partial_gap_evidence_fails(self):
        f = self._sched("continuous"); f["per_chunk"][0].pop("intended_gap_ns"); self.assertFalse(self._nv(f, "continuous", self.C, 0.0, 1234))

    def test_malformed_gap_value_fails(self):
        f = self._sched("continuous"); f["per_chunk"][0]["intended_gap_ns"] = -1; self.assertFalse(self._nv(f, "continuous", self.C, 0.0, 1234))
        f = self._sched("continuous"); f["per_chunk"][0]["intended_gap_ns"] = "x"; self.assertFalse(self._nv(f, "continuous", self.C, 0.0, 1234))
        f = self._sched("continuous"); f["per_chunk"][0]["intended_gap_ns"] = True; self.assertFalse(self._nv(f, "continuous", self.C, 0.0, 1234))

    def test_explicit_burst_mismatch_fails(self):
        f = self._sched("burst-gap", burst=self.C, gap=0.001); self.assertFalse(self._nv(f, "burst-gap", self.C * 2, 0.001, 1234))

    def test_explicit_seed_mismatch_fails(self):
        f = self._sched("bursty-variable", burst=self.C, gap=0.001, seed=1234); self.assertFalse(self._nv(f, "bursty-variable", self.C, 0.001, 999))

    def test_baseline_raw_artifacts_unique_per_invocation(self):
        import subprocess, os
        base_pkg = os.path.dirname(PKG); subprocess.run(["make", "-C", base_pkg], capture_output=True)
        out = tempfile.mkdtemp(); self.addCleanup(shutil.rmtree, out, ignore_errors=True)
        cfg = {"nodes": "0", "integrity": "diagnostic", "continuous_chunk_size": self.C, "burst_size": self.C, "gap": 0.0, "seed": 1234}
        b1 = B.run_baseline_cell(os.path.join(base_pkg, "benchmarks", "prefault_bench.py"), os.path.join(base_pkg, "prefault_pipeline"), "lazy", self.C, cfg, self.TOTAL, "continuous", out, 1, 120)
        b2 = B.run_baseline_cell(os.path.join(base_pkg, "benchmarks", "prefault_bench.py"), os.path.join(base_pkg, "prefault_pipeline"), "lazy", self.C, cfg, self.TOTAL, "continuous", out, 1, 120)
        self.assertNotEqual(b1["raw_dir"], b2["raw_dir"]); self.assertTrue(os.path.isdir(b1["raw_dir"]) and os.path.isdir(b2["raw_dir"]))
        for art in ("campaign.json",):
            self.assertTrue(os.path.exists(os.path.join(b1["raw_dir"], art))); self.assertTrue(os.path.exists(os.path.join(b2["raw_dir"], art)))
        # feeder + per-run artifacts distinct + both preserved
        f1 = [x for x in os.listdir(b1["raw_dir"]) if x.endswith(".feeder.json")]; f2 = [x for x in os.listdir(b2["raw_dir"]) if x.endswith(".feeder.json")]
        self.assertTrue(f1 and f2); self.assertNotEqual(os.path.join(b1["raw_dir"], f1[0]), os.path.join(b2["raw_dir"], f2[0]))
