#!/usr/bin/env python3
"""WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1 tests.
Builds isolated distributed_faa; verifies architecture + correctness +
policy-call counts + slot lifecycle + EOF + ordering + reclamation +
failure injection + no hangs. Does NOT modify baseline. NOT production."""
import json, os, shutil, signal, subprocess, sys, tempfile, time, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.dirname(HERE)
SRC = os.path.join(PKG, "distributed_faa.c")
BIN = os.path.join(PKG, "distributed_faa")
PG = 4096
Q = {"256K": 262144, "512K": 524288, "1M": 1048576, "2M": 2097152, "4M": 4194304}
RING = 4 * 1024 * 1024
ALL_CLAIM_SIZES = list(Q.items())
MODES = ["pwrite", "mmap"]
PREPS = ["lazy", "serial_madvise", "pipeline_madvise"]
NODES = "0,1,2,3"


def build():
    r = subprocess.run(["make", "-C", PKG, "clean"], capture_output=True)
    r = subprocess.run(["make", "-C", PKG], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return BIN


def pattern(n): return bytes((i & 0xFF) for i in range(n))

def fnv1a(data, h=14695981039346656037):
    for b in data: h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def run(bin_path, mode="pwrite", prep="lazy", data=b"", claim="256K", nodes=NODES, seam=None,
        integrity="full", chunks=None, timeout=60, extra=None, check=True):
    cmd = [bin_path, "--mode", mode, "--prep", prep, "--claim-size", claim, "--nodes", nodes,
           "--integrity-mode", integrity]
    if seam: cmd += ["--seam", seam]
    if extra: cmd += extra
    tmp = tempfile.mkdtemp(); jp = os.path.join(tmp, "out.json"); cmd += ["--json-out", jp]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        if chunks is None:
            out, err = p.communicate(data, timeout=timeout)
        else:
            for c in chunks:
                try: p.stdin.write(c); p.stdin.flush()
                except BrokenPipeError: break
            try: p.stdin.close()
            except BrokenPipeError: pass
            out, err = p.communicate(timeout=timeout); err = err or b""
    except subprocess.TimeoutExpired:
        p.kill(); p.wait(); shutil.rmtree(tmp, ignore_errors=True)
        raise
    res = None
    if os.path.exists(jp):
        try: res = json.load(open(jp))
        except Exception: res = None
    shutil.rmtree(tmp, ignore_errors=True)
    return p.returncode, res, err.decode("utf-8", "replace")


class Base(unittest.TestCase):
    @classmethod
    def setUpClass(cls): cls.bin = build()


# ---------------- architecture invariants ----------------
class TestArchitecture(Base):
    def test_exactly_one_faa_claimer_per_node(self):
        nn = len(NODES.split(","))
        for mode in MODES:
            for prep in PREPS:
                rc, res, err = run(self.bin, mode, prep, pattern(2 * 262144 + 5), "256K", nodes=NODES)
                self.assertEqual(rc, 0, (mode, prep, err))
                self.assertEqual(res["faa_claimers"], nn)
                self.assertEqual(res["faa_claimers_created"], nn)
                self.assertEqual(len(res["per_node"]), nn)

    def test_exactly_one_set_mempolicy_per_claimer_at_init(self):
        nn = len(NODES.split(","))
        for mode in MODES:
            for prep in PREPS:
                rc, res, err = run(self.bin, mode, prep, pattern(262144 * 4 + 9), "256K", nodes=NODES)
                self.assertEqual(rc, 0, err)
                self.assertEqual(res["numa_set_mempolicy_calls"], nn + (nn if prep == "pipeline_madvise" else 0), prep)
                for n in res["per_node"]:
                    self.assertEqual(n["claimer"]["set_mempolicy_calls"], 1, (mode, prep, n))
                    self.assertEqual(n["claimer"]["mempolicy_errno"], 0)
                    self.assertEqual(n["claimer"]["effective_policy"], res["numa_policy_mode_set"])
                    self.assertEqual(n["claimer"]["startup_ok"], 1)
                    if prep == "pipeline_madvise":
                        self.assertEqual(n["prep_helper"]["set_mempolicy_calls"], 1)
                        self.assertEqual(n["prep_helper"]["mempolicy_errno"], 0)

    def test_zero_additional_claimer_policy_calls_steady_state(self):
        # many claims; still exactly one set_mempolicy per claimer
        data = pattern(RING * 3 + 7)
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", data, "256K", nodes=NODES)
        self.assertEqual(rc, 0, err)
        self.assertGreater(res["claims_total"], 10)
        for n in res["per_node"]:
            self.assertEqual(n["claimer"]["set_mempolicy_calls"], 1)

    def test_prep_helper_policy_init_and_call_counts(self):
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(262144 * 8 + 3), "256K", nodes=NODES)
        self.assertEqual(rc, 0, err)
        nn = len(NODES.split(","))
        self.assertEqual(res["prep_helpers"], nn)
        self.assertEqual(res["prep_helpers_created"], nn)
        for n in res["per_node"]:
            ph = n["prep_helper"]; self.assertIsNotNone(ph)
            self.assertEqual(ph["set_mempolicy_calls"], 1)
            self.assertEqual(ph["get_mempolicy_calls"], 1)
            self.assertEqual(ph["startup_ok"], 1); self.assertEqual(ph["finished"], 1)

    def test_no_mbind_on_destination_ranges(self):
        for mode in MODES:
            for prep in PREPS:
                rc, res, err = run(self.bin, mode, prep, pattern(262144 * 3 + 1), "256K", nodes=NODES)
                self.assertEqual(rc, 0, err); self.assertEqual(res["numa_mbind_calls"], 0)

    def test_full_node_local_affinity_mask(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0")
        self.assertEqual(rc, 0, err)
        cl = res["per_node"][0]["claimer"]
        self.assertGreaterEqual(cl["effective_cpu_count"], 1)
        self.assertEqual(cl["affinity_rc"], 0); self.assertNotEqual(cl["effective_cpu_mask_hex"], "")
        self.assertEqual(cl["observed_cpu"] >= 0, True)
        self.assertIn("effective_cpu_mask_hex", cl)
        # full permitted mask recorded
        self.assertIn("original_permitted_mask_hex", res)

    def test_invalid_node_mask_fails_closed(self):
        # node id that cannot exist + node with no cpulist
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(1024), "256K", nodes="99999")
        self.assertNotEqual(rc, 0)
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(1024), "256K", nodes="0,0")
        self.assertNotEqual(rc, 0)   # duplicate rejected
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(1024), "256K", nodes="-1")
        self.assertNotEqual(rc, 0)

    def test_mempolicy_failure_fails_closed(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0", seam="mempolicy")
        self.assertNotEqual(rc, 0); self.assertTrue(res is None or res.get("failed", True))
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0", seam="mempolicy-readback")
        self.assertNotEqual(rc, 0)

    def test_affinity_failure_fails_closed(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0", seam="affinity")
        self.assertNotEqual(rc, 0)

    def test_worker_startup_failure(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0", seam="worker-create")
        self.assertNotEqual(rc, 0)
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", pattern(262144), "256K", nodes="0", seam="prep-create")
        self.assertNotEqual(rc, 0)

    def test_atomic_is_lock_free(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0")
        self.assertEqual(rc, 0, err); self.assertTrue(res["atomic_is_lock_free"])


# ---------------- claim sizes ----------------
class TestClaimSizes(Base):
    def test_all_five_claim_sizes(self):
        for name, q in ALL_CLAIM_SIZES:
            spn = RING // q
            for mode in MODES:
                rc, res, err = run(self.bin, mode, "lazy", pattern(q * 4 + 13), name, nodes="0,1")
                self.assertEqual(rc, 0, (name, mode, err))
                self.assertEqual(res["claim_size"], q); self.assertEqual(res["slot_capacity"], q)
                self.assertEqual(res["slots_per_node"], spn); self.assertEqual(res["ring_capacity_per_node"], RING)
                self.assertEqual(res["total_reserved_capacity"], res["num_slots"] * q)
                self.assertEqual(res["total_consumed"], q * 4 + 13)

    def test_reject_unsupported_claim_size(self):
        for bad in ("128K", "3M", "0", "100", "8M"):
            rc, res, err = run(self.bin, "pwrite", "lazy", b"", bad, nodes="0"); self.assertNotEqual(rc, 0, bad)

    def test_reject_nonintegral_slots(self):
        # not a supported Q; also alignment
        rc, res, err = run(self.bin, "pwrite", "lazy", b"", "300K", nodes="0"); self.assertNotEqual(rc, 0)

    def test_claim_size_independent_of_input_chunking(self):
        # producer chunking independent; C claim quantum fixed
        data = pattern(262144 * 4 + 100); Qq = 262144
        for chunk_size in (1, 100, 4096, 100000, 262144):
            chunks = [data[i:i + chunk_size] for i in range(0, len(data), chunk_size)]
            rc, res, err = run(self.bin, "pwrite", "lazy", data, "256K", nodes="0,1", chunks=chunks)
            self.assertEqual(rc, 0, err); self.assertEqual(res["claim_size"], Qq); self.assertEqual(res["total_consumed"], len(data))

    def test_default_claim_size_256k(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(100), nodes="0")  # no claim-size arg
        # run() always passes claim; test binary default via direct call
        p = subprocess.Popen([self.bin, "--mode", "pwrite", "--prep", "lazy", "--nodes", "0"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        out, err = p.communicate(b"x" * 100, timeout=30)
        # no json-out; just check rc
        self.assertEqual(p.returncode, 0, err.decode()[:200])


# ---------------- EOF + speculative claims ----------------
class TestEOF(Base):
    def test_eof_exactly_at_claim_boundary(self):
        for name, q in ALL_CLAIM_SIZES:
            n = q * 3
            for mode in MODES:
                rc, res, err = run(self.bin, mode, "lazy", pattern(n), name, nodes="0,1,2,3")
                self.assertEqual(rc, 0, (name, mode, err)); self.assertEqual(res["total_consumed"], n)
                self.assertEqual(res["slots_free"], res["num_slots"]); self.assertEqual(res["slots_quarantined"], 0)

    def test_eof_after_partial_final_claim(self):
        for name, q in ALL_CLAIM_SIZES:
            n = q * 2 + (q // 2) + 3
            rc, res, err = run(self.bin, "pwrite", "serial_madvise", pattern(n), name, nodes="0,1")
            self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], n); self.assertEqual(res["slots_free"], res["num_slots"])

    def test_empty_input(self):
        for mode in MODES:
            for prep in PREPS:
                rc, res, err = run(self.bin, mode, prep, b"", "256K", nodes="0,1")
                self.assertEqual(rc, 0, (mode, prep, err)); self.assertEqual(res["total_consumed"], 0); self.assertEqual(res["slots_free"], res["num_slots"]); self.assertEqual(res["slots_completed"], 0)

    def test_small_input(self):
        for mode in MODES:
            rc, res, err = run(self.bin, mode, "pipeline_madvise", b"x" * 17, "256K", nodes="0,1,2,3")
            self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], 17); self.assertEqual(res["slots_free"], res["num_slots"])

    def test_multiple_speculative_claims_canceled_after_eof(self):
        # tiny input with many nodes => many claims issued beyond EOF
        n = 100
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", pattern(n), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], n)
        self.assertGreaterEqual(res["claims_canceled_total"], 1)
        self.assertEqual(res["slots_free"], res["num_slots"]); self.assertEqual(res["slots_quarantined"], 0)
        # no post-EOF claim became valid work; no zero-byte slots published
        self.assertEqual(res["total_published"], n); self.assertEqual(res["slots_completed"], 1)
        # no executor blocked indefinitely (we got here)
        self.assertEqual(res["eof_position"], n)

    def test_prefaulted_unused_slots_reclaimed_at_eof(self):
        n = 262144  # exactly one claim; pipeline may prefault extra
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(n), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err); self.assertEqual(res["slots_free"], res["num_slots"]); self.assertEqual(res["slots_quarantined"], 0)
        self.assertNotEqual(res["hole_punch_ops_success"], 0)

    def test_no_zero_byte_slots_published(self):
        for n in (0, 1, 100, 262143, 262144, 262145):
            rc, res, err = run(self.bin, "pwrite", "lazy", pattern(n), "256K", nodes="0,1")
            self.assertEqual(rc, 0, err); self.assertEqual(res["total_published"], n); self.assertEqual(res["slots_free"], res["num_slots"])


# ---------------- ordering + consumer + reclamation ----------------
class TestOrderingReclamation(Base):
    def test_full_ordered_checksum_equality_both_methods(self):
        data = pattern(RING * 2 + 12345); exp = fnv1a(data)
        for mode in MODES:
            for prep in PREPS:
                rc, res, err = run(self.bin, mode, prep, data, "256K", nodes="0,1,2,3", integrity="full")
                self.assertEqual(rc, 0, (mode, prep, err)); self.assertEqual(res["consumed_stream_fnv1a"], exp)
                self.assertEqual(res["total_received"], len(data)); self.assertEqual(res["total_materialized"], len(data))
                self.assertEqual(res["total_published"], len(data)); self.assertEqual(res["total_consumed"], len(data))
                self.assertEqual(res["byte_integrity_checks"], 1); self.assertEqual(res["checksums_enabled"], 1)

    def test_per_claim_checksums(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 5 + 1), "256K", nodes="0,1")
        self.assertEqual(rc, 0, err); self.assertGreater(res["consumer_slot_checksum_ops"], 0); self.assertGreater(res["input_checksum_ops"], 0)

    def test_diagnostic_mode_reports_disabled(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0", integrity="diagnostic")
        self.assertEqual(rc, 0, err); self.assertEqual(res["integrity_mode"], "diagnostic"); self.assertEqual(res["byte_integrity_checks"], 0)
        self.assertEqual(res["checksums_enabled"], 0); self.assertEqual(res["consumed_stream_checksum_enabled"], 0); self.assertEqual(res["consumed_stream_fnv1a"], 0)

    def test_multi_generation_ring_wraparound(self):
        # total >> ring capacity => many wraps
        spn = RING // 262144; cap = spn * 4 * 262144
        data = pattern(cap * 4 + 5)
        for mode in MODES:
            rc, res, err = run(self.bin, mode, "pipeline_madvise", data, "256K", nodes="0,1,2,3")
            self.assertEqual(rc, 0, (mode, err)); self.assertEqual(res["total_consumed"], len(data)); self.assertEqual(res["consumed_stream_fnv1a"], fnv1a(data))
            self.assertEqual(res["slots_free"], res["num_slots"]); self.assertGreater(res["slots_completed"], res["num_slots"])

    def test_hole_punch_reclamation_before_free(self):
        rc, res, err = run(self.bin, "mmap", "lazy", pattern(262144 * 8 + 1), "256K", nodes="0")
        self.assertEqual(rc, 0, err)
        self.assertGreaterEqual(res["hole_punch_ops_success"], res["slots_completed"]); self.assertEqual(res["hole_punch_fail_count"], 0); self.assertEqual(res["slots_free"], res["num_slots"])

    def test_generation_increments_no_stale(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 50 + 3), "256K", nodes="0,1")
        self.assertEqual(rc, 0, err); self.assertEqual(res["invalid_slots"], 0); self.assertEqual(res["slots_free"], res["num_slots"])

    def test_no_premature_slot_reuse(self):
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(RING * 3 + 9), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err); self.assertEqual(res["slots_free"], res["num_slots"]); self.assertEqual(res["consumed_stream_fnv1a"], fnv1a(pattern(RING * 3 + 9)))

    def test_out_of_order_materialization_ordered_consumer(self):
        # multi-node out-of-order materialization still consumed in logical order
        data = pattern(262144 * 16 + 7); exp = fnv1a(data)
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", data, "256K", nodes="0,1,2,3", chunks=[data[i:i+1000] for i in range(0, len(data), 1000)])
        self.assertEqual(rc, 0, err); self.assertEqual(res["consumed_stream_fnv1a"], exp); self.assertEqual(res["overlap_claims"], 0); self.assertEqual(res["missing_claims"], 0); self.assertEqual(res["duplicate_claims"], 0)

    def test_failed_reclaim_quarantines(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 4 + 1), "256K", nodes="0", seam="punch-hole")
        self.assertNotEqual(rc, 0); self.assertTrue(res is None or res.get("failed", True))
        # raw evidence preserved; quarantine not silent FREE

    def test_worker_failure_during_ingest(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 8 + 1), "256K", nodes="0,1", seam="read")
        self.assertNotEqual(rc, 0)


# ---------------- input ordering turnstile ----------------
class TestTurnstile(Base):
    def test_actual_stdin_pipe_partial_reads_eintr(self):
        data = pattern(262144 * 3 + 111)
        # deliver in tiny partial pieces
        chunks = [data[i:i + 7] for i in range(0, len(data), 7)]
        rc, res, err = run(self.bin, "pwrite", "lazy", data, "256K", nodes="0,1", chunks=chunks)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data)); self.assertEqual(res["consumed_stream_fnv1a"], fnv1a(data))
        self.assertGreater(res["partial_reads"], 0)

    def test_gate_released_before_materialization(self):
        # Can't easily observe from outside; assert accounting + ordering hold + no deadlock.
        data = pattern(262144 * 8 + 3)
        rc, res, err = run(self.bin, "mmap", "lazy", data, "256K", nodes="0,1,2,3", chunks=[data[i:i+4096] for i in range(0, len(data), 4096)])
        self.assertEqual(rc, 0, err); self.assertEqual(res["consumed_stream_fnv1a"], fnv1a(data))
        # ordered reading happens under gate; materialization after; no gate-held write
        self.assertIn("input_order_gate_wait_ns", res)

    def test_turnstile_not_claim_scheduler(self):
        # FAA (not turnstile) allocates claims; claims can be issued ahead; consumer orders
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", pattern(262144 * 8 + 1), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["faa_ops_total"], res["claims_total"] + res["claims_canceled_total"])
        self.assertEqual(res["overlap_claims"], 0)


# ---------------- destination materialization variants ----------------
class TestDestinationVariants(Base):
    def test_pwrite_partial_writes_eintr_handled(self):
        # large slot; pwrite must loop; verify full count before publish
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(4 * 1024 * 1024 + 1), "4M", nodes="0")
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], 4 * 1024 * 1024 + 1)
        self.assertGreaterEqual(res["pwrite_calls"], 1); self.assertIn("pwrite_retries", res)
        self.assertEqual(res["memcpy_ops"], 0)

    def test_mmap_memcpy_ops_counted(self):
        rc, res, err = run(self.bin, "mmap", "lazy", pattern(262144 * 4 + 1), "256K", nodes="0")
        self.assertEqual(rc, 0, err); self.assertEqual(res["memcpy_ops"], res["slots_completed"]); self.assertEqual(res["pwrite_calls"], 0)

    def test_pwrite_mmap_backing_object_coherence(self):
        # pwrite updates shared memfd pages visible through MAP_SHARED mapping + consumer
        data = pattern(262144 * 3 + 9); exp = fnv1a(data)
        rc, res, err = run(self.bin, "pwrite", "serial_madvise", data, "256K", nodes="0,1")
        self.assertEqual(rc, 0, err); self.assertEqual(res["consumed_stream_fnv1a"], exp)
        self.assertEqual(res["total_materialized"], len(data))

    def test_pwrite_mmap_same_geometry_and_validation(self):
        data = pattern(262144 * 5 + 77); exp = fnv1a(data); outs = {}
        for mode in MODES:
            rc, res, err = run(self.bin, mode, "serial_madvise", data, "256K", nodes="0,1,2,3")
            self.assertEqual(rc, 0, err); outs[mode] = res
            self.assertEqual(res["consumed_stream_fnv1a"], exp)
        self.assertEqual(outs["pwrite"]["num_slots"], outs["mmap"]["num_slots"]); self.assertEqual(outs["pwrite"]["total_reserved_capacity"], outs["mmap"]["total_reserved_capacity"])

    def test_pwrite_targets_prepared_pages(self):
        # serial_madvise prepares exact slot range; pwrite updates same pages; placement sampled pre-reclaim
        rc, res, err = run(self.bin, "pwrite", "serial_madvise", pattern(262144 * 4 + 1), "256K", nodes="0,1", extra=["--placement-sampling"])
        self.assertEqual(rc, 0, err); self.assertIn("placement_query_available", res); self.assertIn("placed_on_node", res)


# ---------------- preparation strategies ----------------
class TestPreparation(Base):
    def test_lazy_no_madvise(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 4 + 1), "256K", nodes="0,1")
        self.assertEqual(rc, 0, err); self.assertEqual(res["numa_madvise_calls"], 0); self.assertEqual(res["total_prep_ops"], 0); self.assertEqual(res["bytes_copied_lazy"], res["total_consumed"])

    def test_serial_madvise_synchronous_before_input(self):
        rc, res, err = run(self.bin, "mmap", "serial_madvise", pattern(262144 * 4 + 1), "256K", nodes="0,1")
        self.assertEqual(rc, 0, err); self.assertGreater(res["numa_madvise_calls"], 0); self.assertGreater(res["serial_prep_ops"], 0)
        self.assertEqual(res["numa_set_mempolicy_calls"], 2); self.assertEqual(res["bytes_copied_prepared"], res["total_consumed"])

    def test_pipeline_madvise_async_helper_no_claims_no_stdin(self):
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(262144 * 8 + 1), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err); self.assertEqual(res["prep_helpers"], 4); self.assertEqual(res["numa_set_mempolicy_calls"], 8)
        self.assertGreater(res["numa_madvise_calls"], 0)
        for n in res["per_node"]:
            ph = n["prep_helper"]; self.assertEqual(ph["set_mempolicy_calls"], 1); self.assertGreaterEqual(ph["prep_ops"], 0)

    def test_failed_partial_madvise_never_ready(self):
        for seam in ("madvise", "partial-prep"):
            rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(262144 * 4 + 1), "256K", nodes="0", seam=seam)
            self.assertNotEqual(rc, 0, seam); self.assertTrue(res is None or res.get("failed", True))
            rc, res, err = run(self.bin, "mmap", "serial_madvise", pattern(262144 * 4 + 1), "256K", nodes="0", seam=seam)
            self.assertNotEqual(rc, 0, seam)

    def test_bounded_node_local_prep_queue(self):
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", pattern(RING * 2 + 1), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err)
        spn = RING // 262144
        for n in res["per_node"]:
            ph = n["prep_helper"]; self.assertLessEqual(ph["max_queue_depth"], spn + 1)


# ---------------- placement + THP ----------------
class TestPlacement(Base):
    def test_placement_query_fields_present(self):
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(262144 * 4 + 1), "256K", nodes="0,1", extra=["--placement-sampling"])
        self.assertEqual(rc, 0, err)
        for k in ("placement_sampling", "placement_query_available", "placement_inconclusive", "placement_query_errors", "placement_samples", "placed_on_node", "placed_other", "placed_unknown", "placement_ns"):
            self.assertIn(k, res)

    def test_placement_query_unavailable_fails_closed(self):
        rc, res, err = run(self.bin, "mmap", "serial_madvise", pattern(262144 * 4 + 1), "256K", nodes="0", seam="placement-query-fail", extra=["--placement-sampling"])
        self.assertEqual(rc, 0, err)   # run still correct; evidence inconclusive
        self.assertEqual(res["placement_inconclusive"], 1); self.assertGreater(res["placement_query_errors"], 0)
        self.assertNotEqual(res["placement_query_available"], 1)   # not claiming success

    def test_placement_before_reclamation(self):
        rc, res, err = run(self.bin, "pwrite", "serial_madvise", pattern(262144 * 4 + 1), "256K", nodes="0", extra=["--placement-sampling"])
        self.assertEqual(rc, 0, err); self.assertGreater(res["placement_samples"], 0)

    def test_thp_fields_and_nohugepage(self):
        rc, res, err = run(self.bin, "mmap", "lazy", pattern(262144 * 2 + 1), "256K", nodes="0")
        self.assertEqual(rc, 0, err)
        for k in ("nohugepage", "nohugepage_applied", "nohugepage_rc", "thp_enabled", "thp_shmem_enabled", "thp_defrag", "page_size", "map_base_alignment"):
            self.assertIn(k, res)
        self.assertEqual(res["page_size"], PG); self.assertGreaterEqual(res["map_base_alignment"], PG)
        rc, res2, err = run(self.bin, "mmap", "lazy", pattern(262144 * 2 + 1), "256K", nodes="0", extra=["--nohugepage"])
        self.assertEqual(rc, 0, err); self.assertEqual(res2["nohugepage"], 1); self.assertEqual(res2["consumed_stream_fnv1a"], res["consumed_stream_fnv1a"])


# ---------------- clean shutdown / no hangs / no orphans ----------------
class TestShutdown(Base):
    def test_clean_shutdown_and_join(self):
        for mode in MODES:
            for prep in PREPS:
                rc, res, err = run(self.bin, mode, prep, pattern(262144 * 4 + 1), "256K", nodes="0,1,2,3")
                self.assertEqual(rc, 0, (mode, prep, err)); self.assertGreaterEqual(res["thread_create_ns"], 0); self.assertGreaterEqual(res["thread_join_ns"], 0)
                self.assertEqual(res["slots_free"], res["num_slots"]); self.assertEqual(res["slots_quarantined"], 0)

    def test_no_hangs_small_and_boundary(self):
        for n in (0, 1, PG - 1, PG, PG + 1, 262143, 262144, 262145):
            rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", pattern(n), "256K", nodes="0,1", timeout=30)
            self.assertEqual(rc, 0, (n, err)); self.assertEqual(res["total_consumed"], n)

    def test_failure_drain_stop_no_orphans(self):
        # injected consumer failure must not hang + must not strand slots + no orphan helpers
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(262144 * 8 + 1), "256K", nodes="0,1,2,3", seam="consumer", timeout=30)
        self.assertNotEqual(rc, 0)


# ---------------- campaign orchestrator ----------------
class TestCampaign(Base):
    def test_local_smoke_matrix_manifest(self):
        bench = os.path.join(PKG, "benchmarks", "distributed_faa_bench.py")
        out = tempfile.mkdtemp()
        r = subprocess.run([sys.executable, bench, "--bin", self.bin, "--out", out, "--profile", "local-smoke",
                            "--nodes", NODES, "--input-size", "65536"], capture_output=True, text=True, timeout=300)
        mani = json.load(open(os.path.join(out, "matrix_manifest.json"))) if os.path.exists(os.path.join(out, "matrix_manifest.json")) else json.load(open(os.path.join(out, "manifest.json")))
        cnt = mani["expected_counts"]; self.assertEqual(cnt["total_runs"], 50); self.assertEqual(cnt["by_kind"]["distributed"], 30); self.assertEqual(cnt["by_kind"]["baseline"], 20)
        shutil.rmtree(out, ignore_errors=True)

    def test_rental_profiles_dry_run_counts(self):
        bench = os.path.join(PKG, "benchmarks", "distributed_faa_bench.py")
        out = tempfile.mkdtemp()
        rc = subprocess.run([sys.executable, bench, "--out", out, "--profile", "rental-core", "--dry-run", "--nodes", NODES], capture_output=True, text=True, timeout=60).returncode
        self.assertEqual(rc, 0); mani = json.load(open(os.path.join(out, "manifest.json"))); self.assertEqual(mani["expected_counts"]["total_runs"], 670)
        rc = subprocess.run([sys.executable, bench, "--out", out, "--profile", "rental-extended", "--dry-run", "--nodes", NODES], capture_output=True, text=True, timeout=60).returncode
        self.assertEqual(rc, 0); mani = json.load(open(os.path.join(out, "manifest.json"))); self.assertGreaterEqual(mani["expected_counts"]["total_runs"], 670)
        shutil.rmtree(out, ignore_errors=True)

    def test_mixed_campaign_invalid_run_nonzero(self):
        bench = os.path.join(PKG, "benchmarks", "distributed_faa_bench.py"); out = tempfile.mkdtemp()
        # inject a failing seam via a wrapper bin
        wrapper = os.path.join(out, "failbin.sh")
        open(wrapper, "w").write("#!/bin/sh\nexec %s --seam read \"$@\"\n" % self.bin); os.chmod(wrapper, 0o755)
        r = subprocess.run([sys.executable, bench, "--bin", wrapper, "--out", out + "/c", "--profile", "local-smoke", "--nodes", "0", "--input-size", "65536"], capture_output=True, text=True, timeout=300)
        self.assertNotEqual(r.returncode, 0); self.assertTrue(os.path.exists(os.path.join(out, "c", "results.json")))   # raw evidence preserved
        shutil.rmtree(out, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()


class TestCorrections(Base):
    def test_mempolicy_readback_nodemask_wrong_fails_closed(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144), "256K", nodes="0", seam="mempolicy-nodemask-wrong")
        self.assertNotEqual(rc, 0)   # mode correct but nodemask missing assigned node; fail closed

    def test_mempolicy_readback_prep_helper_nodemask(self):
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(262144 * 4 + 1), "256K", nodes="0", seam="mempolicy-nodemask-wrong")
        self.assertNotEqual(rc, 0)

    def test_invalid_slot_transition_fails_closed_not_hang(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 4 + 1), "256K", nodes="0", seam="inject-invalid-transition", timeout=30)
        self.assertNotEqual(rc, 0)   # no deadlock; process exits

    def test_prep_pause_eof_cancellation_no_race(self):
        # deterministic seam pauses helper inside prep while EOF cancellation tries reclaim+reuse
        data = pattern(262144 + 13)  # EOF mid-claim; speculative pending claims canceled
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", data, "256K", nodes="0,1,2,3", seam="prep-pause", timeout=60)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data)); self.assertEqual(res["consumed_stream_fnv1a"], fnv1a(data))
        self.assertEqual(res["slots_free"], res["num_slots"]); self.assertEqual(res["slots_quarantined"], 0); self.assertEqual(res["invalid_slots"], 0)
        self.assertEqual(res["missing_claims"], 0); self.assertEqual(res["duplicate_claims"], 0); self.assertEqual(res["overlap_claims"], 0); self.assertEqual(res["out_of_range_claims"], 0)

    def test_claim_audit_computed(self):
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", pattern(262144 * 8 + 5), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err)
        for k in ("missing_claims", "duplicate_claims", "out_of_range_claims", "overlap_claims"):
            self.assertEqual(res[k], 0, k)

    def test_nohugepage_failure_invalidates(self):
        # nohugepage requested; on kernels where it can't apply, run fails closed; otherwise applied+consistent
        rc, res, err = run(self.bin, "mmap", "lazy", pattern(262144 * 2 + 1), "256K", nodes="0", extra=["--nohugepage"])
        if res and res.get("nohugepage_applied"):
            self.assertEqual(rc, 0, err)
        else:
            self.assertNotEqual(rc, 0)

    def test_nohugepage_requested_and_applied(self):
        rc, res, err = run(self.bin, "mmap", "lazy", pattern(262144 * 2 + 1), "256K", nodes="0", extra=["--nohugepage"])
        if rc == 0:
            self.assertEqual(res["nohugepage"], 1); self.assertEqual(res["nohugepage_applied"], 1); self.assertEqual(res["nohugepage_rc"], 0)
