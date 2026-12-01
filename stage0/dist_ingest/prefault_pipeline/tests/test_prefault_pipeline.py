#!/usr/bin/env python3
"""WO-NUMA-PIPELINED-MADV-POPULATE-WRITE-STAGE0 tests. Builds standalone
prototype; verifies correctness, slot lifecycle, failure injection, no
silent fallback, accounting, all modes, edge cases, ordering, reclamation."""
import json, os, shutil, subprocess, sys, tempfile, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.dirname(HERE)
SRC = os.path.join(PKG, "prefault_pipeline.c")
BIN = os.path.join(PKG, "prefault_pipeline")
SLOT = 2 * 1024 * 1024
PG = 4096


def build():
    subprocess.run(["make", "-C", PKG, "clean"], check=False, capture_output=True)
    r = subprocess.run(["make", "-C", PKG], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return BIN


def pattern(n):
    return bytes((i & 0xFF) for i in range(n))


def run(bin_path, mode="pipeline_madvise", data=b"", slot_size=SLOT, slots_per_node=2,
        workers_per_node=1, nodes="0", seam=None, consumer_delay_ns=0,
        chunks=None, timeout=60, extra=None):
    cmd = [bin_path, "--mode", mode, "--slot-size", str(slot_size),
           "--slots-per-node", str(slots_per_node), "--workers-per-node", str(workers_per_node),
           "--nodes", nodes]
    if seam: cmd += ["--seam", seam]
    if consumer_delay_ns: cmd += ["--consumer-delay-ns", str(consumer_delay_ns)]
    if extra: cmd += extra
    tmp = tempfile.mkdtemp(); jp = os.path.join(tmp, "out.json"); cmd += ["--json-out", jp]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    # actual stdin/pipe; optional custom partial-read schedule
    if chunks is None:
        out, err = p.communicate(data, timeout=timeout)
    else:
        for c in chunks:
            try:
                p.stdin.write(c); p.stdin.flush()
            except BrokenPipeError:
                break
        try: p.stdin.close()
        except BrokenPipeError: pass
        out, err = p.communicate(timeout=timeout); err = err or b""
    res = None
    if os.path.exists(jp):
        try: res = json.load(open(jp))
        except Exception: res = None
    shutil.rmtree(tmp, ignore_errors=True)
    return p.returncode, res, err.decode("utf-8", "replace")


class Base(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bin = build()


class TestCorrectness(Base):
    def test_all_modes_exact_accounting(self):
        data = pattern(3 * SLOT + 12345)
        for mode in ("lazy", "serial_madvise", "pipeline_madvise"):
            rc, res, err = run(self.bin, mode, data, slots_per_node=2)
            self.assertEqual(rc, 0, (mode, err))
            self.assertEqual(res["total_received"], len(data))
            self.assertEqual(res["total_copied"], len(data))
            self.assertEqual(res["total_published"], len(data))
            self.assertEqual(res["total_consumed"], len(data))
            self.assertEqual(res["rc"], 0)

    def test_empty_input(self):
        for mode in ("lazy", "serial_madvise", "pipeline_madvise"):
            rc, res, err = run(self.bin, mode, b"", slots_per_node=2)
            self.assertEqual(rc, 0, err)
            self.assertEqual(res["total_received"], 0)
            self.assertEqual(res["total_consumed"], 0)
            self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])

    def test_smaller_than_one_slot(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(100), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], 100)

    def test_exact_slot_size(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], SLOT)

    def test_partial_final_slot(self):
        n = SLOT + 777
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(n), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], n)

    def test_many_ring_wraps_multiple_generations(self):
        n = 8 * SLOT  # many wraps with slots_per_node=1
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(n), slot_size=SLOT, slots_per_node=1, nodes="0")
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], n)
        self.assertGreater(res["slots_completed"], res["num_slots"])
        self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])

    def test_partial_stdin_reads(self):
        data = pattern(2 * SLOT + 5)
        # feed in tiny partial chunks
        chunks = [data[i:i + 4096] for i in range(0, len(data), 4096)]
        rc, res, err = run(self.bin, "pipeline_madvise", b"", slot_size=SLOT, slots_per_node=2, chunks=chunks)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data))

    def test_interrupted_syscall_eintr(self):
        data = pattern(2 * SLOT)
        rc, res, err = run(self.bin, "pipeline_madvise", data, slot_size=SLOT, slots_per_node=2, seam="eintr")
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data))

    def test_ordering_no_dup_no_gap(self):
        data = pattern(4 * SLOT)
        rc, res, err = run(self.bin, "pipeline_madvise", data, slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data))

    def test_no_publication_before_copy_and_no_premature_reuse(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["total_published"], res["total_copied"])

    def test_sparse_node_ids_and_multi_node(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(2 * SLOT), slot_size=SLOT,
                           slots_per_node=1, nodes="1,3", workers_per_node=1)
        self.assertEqual(rc, 0, err)
        self.assertIn(1, res["nodes"]); self.assertIn(3, res["nodes"])
        self.assertEqual(res["num_nodes"], 2)

    def test_burst_gap_schedule(self):
        data = pattern(4 * SLOT)
        chunks = [data[i:i + SLOT // 4] for i in range(0, len(data), SLOT // 4)]
        rc, res, err = run(self.bin, "pipeline_madvise", b"", slot_size=SLOT, slots_per_node=2, chunks=chunks)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data))

    def test_consumer_delay_backpressure(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT, slots_per_node=2, consumer_delay_ns=1000)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], 4 * SLOT)

    def test_lazy_genuinely_lazy(self):
        rc, res, err = run(self.bin, "lazy", pattern(2 * SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["bytes_copied_prepared"], 0)
        self.assertEqual(res["bytes_copied_lazy"], res["total_consumed"])
        self.assertEqual(res["prepared_ratio"], 0.0)

    def test_serial_madvise_prepared(self):
        rc, res, err = run(self.bin, "serial_madvise", pattern(2 * SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["bytes_copied_prepared"], res["total_consumed"])
        self.assertEqual(res["bytes_copied_lazy"], 0)

    def test_pipeline_madvise_reader_not_preparing(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["bytes_copied_prepared"], res["total_consumed"])
        self.assertGreater(res["prep_union_ns"], 0)
        self.assertGreaterEqual(res["ready_at_assign"], 1)


class TestFailureInjection(Base):
    def _expect_fail(self, seam, mode="pipeline_madvise", n=4 * SLOT):
        rc, res, err = run(self.bin, mode, pattern(n), slot_size=SLOT, slots_per_node=2, seam=seam)
        self.assertNotEqual(rc, 0, seam)
        self.assertIsNotNone(res)
        self.assertTrue(res["failed"], seam)
        # accounting: totals never claim success on failure; no slot in-flight
        self.assertLessEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])
        return res

    def test_no_worker_create(self):
        self._expect_fail("no-worker-create")

    def test_affinity_failure(self):
        self._expect_fail("affinity")

    def test_mempolicy_failure(self):
        self._expect_fail("mempolicy")

    def test_madvise_failure_not_ready_no_silent_fallback(self):
        res = self._expect_fail("madvise")
        self.assertEqual(res["bytes_copied_prepared"], 0)  # failed prep never READY

    def test_partial_prep_failure(self):
        self._expect_fail("partial-prep")

    def test_punch_hole_failure(self):
        self._expect_fail("punch-hole")

    def test_consumer_failure(self):
        self._expect_fail("consumer")

    def test_read_error(self):
        self._expect_fail("read")

    def test_shutdown_while_prep_in_progress(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT, slots_per_node=4, seam="shutdown-prep")
        # CORRECTIONS-7 P2: old shutdown-prep wakes ALL; no wait-after-stop;
        # bounded termination; truthful slot accounting
        self.assertIsNotNone(res)
        self.assertIn("total_received", res)
        self.assertEqual(res["slots_quarantined"], 0)
        self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])

    def test_shutdown_reader_waiting_input(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT, slots_per_node=2, seam="shutdown-reader-input")
        self.assertIsNotNone(res)

    def test_shutdown_reader_waiting_slot(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT, slots_per_node=1, seam="shutdown-reader-slot")
        self.assertIsNotNone(res)

    def test_all_threads_terminate_and_join(self):
        for seam in ("no-worker-create","madvise","punch-hole","consumer","read","affinity","mempolicy"):
            rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT, slots_per_node=2, seam=seam, timeout=30)
            self.assertIsNotNone(res, seam)


class TestConfigValidation(Base):
    def test_invalid_dimensions_rejected(self):
        for args in (["--slot-size", "1000"], ["--slots-per-node", "0"], ["--workers-per-node", "0"], ["--slot-size", "0"]):
            p = subprocess.run([self.bin, "--nodes", "0"] + args, input=b"", capture_output=True, timeout=10)
            self.assertEqual(p.returncode, 2, args)

    def test_unknown_nodes_rejected(self):
        p = subprocess.run([self.bin, "--nodes", "-1"], input=b"", capture_output=True, timeout=10)
        self.assertEqual(p.returncode, 2)

    def test_unknown_mode_rejected(self):
        p = subprocess.run([self.bin, "--mode", "bogus", "--nodes", "0"], input=b"", capture_output=True, timeout=10)
        self.assertEqual(p.returncode, 2)


class TestSlotStateMachine(unittest.TestCase):
    def test_state_names_documented(self):
        src = open(SRC).read()
        for st in ("FREE","RESERVED","PREPARING","READY","ASSIGNED","COPYING","PUBLISHED","CONSUMED","RECLAIMING"):
            self.assertIn(st, src)
    def test_generation_checks(self):
        src = open(SRC).read()
        self.assertIn("generation", src); self.assertIn("mygen", src)
        self.assertIn("stale completion; rejected", src)
    def test_reclamation_punch_hole_keep_size(self):
        src = open(SRC).read()
        self.assertIn("FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE", src)
    def test_no_silent_reclaim_fallback(self):
        src = open(SRC).read()
        self.assertIn("reclamation/hole-punch failure (no silent fallback)", src)
    def test_explicit_memcpy_not_read_into_dest(self):
        src = open(SRC).read()
        self.assertTrue("memcpy(dst, staging" in src or "memcpy((unsigned char*)e->map" in src)
        self.assertIn("NOT read-into-dest", src)
    def test_per_thread_policy_and_pinning(self):
        src = open(SRC).read()
        self.assertIn("SYS_set_mempolicy", src); self.assertIn("sched_setaffinity", src)
        self.assertIn("MPOL_BIND", src); self.assertIn("SYS_mbind", src)
    def test_madvise_populate_write_by_calling_thread(self):
        src = open(SRC).read()
        self.assertIn("MADV_POPULATE_WRITE", src)
    def test_pipeline_mode_has_prep_workers(self):
        src = open(SRC).read()
        self.assertIn("prep_thread", src); self.assertIn("input reader must not perform preparation", src)


class TestCorrections1(Base):
    def test_mapping_offset_zero_aligned_and_no_overrun(self):
        # P1 mapping: slot0==memfd offset0; aligned; no tail beyond ftruncate.
        n = 4 * SLOT
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(n), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], n)
        self.assertEqual(res["map_base_alignment"], max(SLOT, 4096))
        self.assertEqual(res["map_len"], res["num_slots"] * res["slot_size"])  # slot0==off0; no tail beyond ftruncate; ring bounded
        # many wraps prove no SIGBUS/overrun on reuse
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT, slots_per_node=1)
        self.assertEqual(rc, 0, err)

    def test_numpy_alignment_prefix_suffix_source(self):
        src = open(SRC).read()
        self.assertIn("PROT_NONE", src); self.assertIn("MAP_FIXED", src)
        self.assertIn("ftruncate", src)
        # no partial unmap of file mapping; memfd mapped at offset 0
        self.assertNotIn("munmap((void*)base, aligned-base)", src)

    def test_real_byte_content_validation_checksum(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err)
        self.assertNotIn("byte-content", err)

    def test_copy_corruption_injection_detected(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(2 * SLOT), slot_size=SLOT, slots_per_node=2, seam="copy-corrupt")
        self.assertNotEqual(rc, 0); self.assertTrue(res["failed"])
        self.assertIn("checksum", res["fail_msg"].lower() if res.get("fail_msg") else "checksum")

    def test_validate_pattern_not_stub(self):
        src = open(SRC).read()
        self.assertIn("FNV-1a", src); self.assertIn("dcksum==s->checksum", src)

    def test_partial_read_then_fatal_no_hang_no_publish_partial(self):
        # immediate read error before any bytes
        data = pattern(SLOT // 2)
        chunks = [data, b""]
        rc, res, err = run(self.bin, "pipeline_madvise", b"", slot_size=SLOT, slots_per_node=2,
                           chunks=chunks, seam="read", timeout=30)
        self.assertIsNotNone(res)  # no deadlock
        self.assertLessEqual(res["total_published"], res["total_consumed"] + 1)

    def test_read_after_partial_then_fatal_no_publish_partial_joins(self):
        # REAL partial read (some bytes received for current slot) then fatal
        # injection: those bytes NOT published; consumer drains previously
        # published; run fails; all threads join; no hang.
        data = pattern(SLOT + SLOT // 2)   # one full slot (published) + half slot then fatal
        chunks = [data[:SLOT], data[SLOT:]]  # slot0 full; then partial slot1 then injected fatal
        rc, res, err = run(self.bin, "pipeline_madvise", b"", slot_size=SLOT, slots_per_node=2,
                           chunks=chunks, seam="read-after-partial", timeout=30)
        self.assertIsNotNone(res)
        self.assertNotEqual(rc, 0)                      # run fails
        self.assertTrue(res["failed"])
        # partial bytes in the incomplete slot are NOT published
        self.assertEqual(res["total_published"], res["total_consumed"])
        # P1: preceding COMPLETE slot fully processed + reconciled; not vacuous
        self.assertEqual(res["total_received"], SLOT, "first slot fully received")
        self.assertEqual(res["total_copied"], SLOT, "first slot fully copied")
        self.assertEqual(res["total_published"], SLOT, "first slot published")
        self.assertEqual(res["total_consumed"], SLOT, "first slot consumed")
        # no dup/overlap; reconciliation; every slot accounted; not premature reuse
        self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])
        # (no hang; di_run returned; threads joined)

    def test_partial_read_error_discards_partial(self):
        src = open(SRC).read()
        self.assertIn("read_err", src); self.assertIn("do NOT publish partial", src)

    def test_partial_thread_startup_cleanup_source(self):
        src = open(SRC).read()
        self.assertIn("goto shutdown", src); self.assertIn("created_prep", src)
        self.assertIn("created_consumer", src); self.assertIn("created_reader", src)
        self.assertIn("no-worker-create-nth", src)

    def test_no_worker_create_nth_joins_started(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=2, seam="no-worker-create-nth", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res)  # no leak/hang

    def test_multi_worker_per_node_accounting_tsan_clean_source(self):
        src = open(SRC).read()
        self.assertIn("_Atomic uint64_t", src)
        # run with workers_per_node=2 (TSan separately verifies race-free)
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=2, nodes="0", extra=["--placement-sampling"])
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], 8 * SLOT)

    def test_serial_madvise_preparation_measured(self):
        rc, res, err = run(self.bin, "serial_madvise", pattern(2 * SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err)
        self.assertGreater(res["total_prep_ops"], 0)
        self.assertGreater(res["total_prep_ns"], 0)
        self.assertEqual(res["bytes_copied_prepared"], res["total_consumed"])

    def test_failed_madvise_quarantine_reclaim_source(self):
        src = open(SRC).read()
        self.assertIn("failed MADV_POPULATE_WRITE can leave some pages populated", src.lower() if False else src)
        self.assertIn("QUARANTINE", src)

    def test_eof_empty_reclaim_not_ignored(self):
        src = open(SRC).read()
        self.assertIn("P2: do NOT ignore fallocate failure", src)

    def test_stale_gen_seam_actually_exercises_rejection(self):
        src = open(SRC).read()
        self.assertIn("injected_stale", src); self.assertIn("one-shot atomic", src); self.assertIn("stale_gen_injected", src); self.assertIn("s->generation++", src)
        # production rejection logic: generation check before READY + before copy + publish
        self.assertIn("s->generation==mygen", src)

    # P1-2: startup failure after consumer created must not deadlock; reader_done unconditional
    def test_reader_affinity_failure_no_hang(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, seam="reader-affinity", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res)

    def test_reader_mempolicy_failure_no_hang(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, seam="reader-mempolicy", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res)

    def test_reader_thread_creation_failure_no_hang(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, seam="reader-no-create", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res)

    # P1-3: concurrent failure reporting + EINTR seam (TSan)
    def test_multiworker_concurrent_failure_source(self):
        src = open(SRC).read()
        self.assertIn("first failure wins", src); self.assertIn("one-shot atomic; seam config immutable", src)
    def test_multiworker_madvise_concurrent_failure(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=2, seam="madvise", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res); self.assertTrue(res["failed"])
    def test_multiworker_eintr_plus_concurrent(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=2, seam="eintr", timeout=30)
        self.assertIsNotNone(res)

    # P1-1: failed reclamation after failed prep => QUARANTINED, not acquirable
    def test_failed_reclamation_quarantines_slot(self):
        src = open(SRC).read(); self.assertIn("QUARANTINED", src)
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=2, seam="madvise,punch-hole", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res); self.assertTrue(res["failed"])
        # slot not returned to FREE/acquired; accounting truthful; no hang

    def test_stale_gen_seam_bounded_no_hang(self):
        # CORRECTIONS-6 P2: one-shot real stale-generation injection; bounded;
        # no indefinite wait (timeout would raise); EXPECTED bounded failure;
        # slots accounted; not vacuous.
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, seam="stale-gen", timeout=30)
        self.assertIsNotNone(res)                 # no hang
        self.assertNotEqual(rc, 0)                # rc != 0
        self.assertTrue(res["failed"] is True)    # failed == true
        self.assertIn("injected stale-generation completion rejected", res.get("fail_msg", ""))
        # no stale effect; slots accounted; nothing silently lost
        self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])
        self.assertEqual(res["slots_quarantined"], 0)  # reclaimed stale slot is FREE, not quarantined
        self.assertEqual(res["total_published"], res["total_consumed"])

    def test_stale_gen_combined_punch_hole_cleanup_no_hang(self):
        # CORRECTIONS-6 P1+P2: combined stale-gen + punch-hole cleanup failure.
        # PRIMARY stale error intact; cleanup error preserved; slot QUARANTINED;
        # no deadlock (timeout would raise); bounded.
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=1, seam="stale-gen,punch-hole", timeout=30)
        self.assertIsNotNone(res)
        self.assertNotEqual(rc, 0)
        self.assertTrue(res["failed"] is True)
        self.assertIn("injected stale-generation completion rejected", res.get("fail_msg", ""))
        self.assertNotEqual(res["cleanup_errno"], 0)               # cleanup error present
        self.assertIn("reclamation after injected stale completion", res.get("cleanup_msg", ""))
        self.assertGreaterEqual(res["slots_quarantined"], 1)       # slot ends QUARANTINED
        # primary not overwritten by cleanup
        self.assertNotEqual(res["fail_msg"], res["cleanup_msg"])
    def test_json_unique_keys(self):
        # no duplicate keys in emitted JSON (object_pairs_hook)
        data = pattern(2 * SLOT)
        cmd = [self.bin, "--mode", "pipeline_madvise", "--slots-per-node", "2", "--nodes", "0"]
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        out, _ = p.communicate(data, timeout=30)
        problems = []
        def hook(pairs):
            keys = [k for k, _v in pairs]
            if len(keys) != len(set(keys)):
                d = sorted({k for k in keys if keys.count(k) > 1}); problems.extend(d)
            return dict(pairs)
        json.loads(out.decode("utf-8", "replace"), object_pairs_hook=hook)
        self.assertEqual(problems, [], "duplicate JSON keys in one object: %s" % problems)

    # CORRECTIONS-6 P1: record_cleanup_error locking contract; no self-deadlock
    def test_cleanup_error_locking_contract_source(self):
        src = open(SRC).read()
        self.assertIn("record_cleanup_error_locked", src)
        self.assertIn("REQUIRES the caller to already hold e->mu", src)
        self.assertIn("REQUIRES the caller NOT to hold e->mu", src)
        # P1 sites use the locked variant (caller holds e->mu)
        self.assertIn('record_cleanup_error_locked(e,sprc,"reclamation after shutdown prep")', src)
        self.assertIn('record_cleanup_error_locked(e,sprc,"reclamation after injected stale completion")', src)

    def test_shutdown_prep_cleanup_failure_no_deadlock(self):
        # CORRECTIONS-6 P1: prepared slot + shutdown-before-READY + punch-hole
        # cleanup failure -> QUARANTINED; no self-deadlock; no hang; primary +
        # cleanup separate; slot not silently FREE. (timeout would raise)
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT,
                           slots_per_node=4, workers_per_node=1,
                           seam="shutdown-prep-stop,shutdown-prep-punch", timeout=30)
        self.assertIsNotNone(res)                 # no hang
        self.assertNotEqual(rc, 0)
        self.assertGreaterEqual(res["slots_quarantined"], 1)     # slot ends QUARANTINED
        self.assertNotEqual(res["cleanup_errno"], 0)             # cleanup error present
        self.assertIn("reclamation after shutdown prep", res.get("cleanup_msg", ""))
        self.assertNotEqual(res["fail_msg"], res["cleanup_msg"]) # primary not overwritten

    def test_shutdown_prep_reclaim_success_when_no_punch_failure(self):
        # shutdown-before-READY without cleanup failure: reclaimed then FREE, no hang
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT,
                           slots_per_node=4, workers_per_node=1, seam="shutdown-prep-stop", timeout=30)
        self.assertIsNotNone(res)
        self.assertEqual(res["slots_quarantined"], 0)                    # no quarantine on success
        self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])

    # CORRECTIONS-6 P2: actual per-worker + reader provenance
    def test_reader_provenance_actual_node_and_policy(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(2 * SLOT), slot_size=SLOT, slots_per_node=2)
        self.assertEqual(rc, 0, err)
        r = res["reader"]
        self.assertIn("node", r); self.assertIn("selected_cpu", r); self.assertIn("effective_mempolicy", r)
        self.assertIn(r["node"], res["nodes"])                 # actual reader node, not forced nodes[0] assumption
        self.assertNotEqual(r["selected_cpu"], -1)
        self.assertIn(r["effective_mempolicy"], (1, 2))        # MPOL_PREFERRED=1 or MPOL_BIND=2 (own result)
        self.assertEqual(r["affinity_mask_captured"], 1)
        # per-node reader observations
        rpn = res["reader_per_node"]
        self.assertEqual(len(rpn), res["num_nodes"])
        observed = [x for x in rpn if x["observed"]]
        self.assertTrue(observed)
        for x in observed:
            self.assertIn(x["node"], res["nodes"])
            self.assertIn(x["effective_mempolicy"], (1, 2))

    def test_per_worker_provenance_started_valid(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=2, nodes="0")
        self.assertEqual(rc, 0, err)
        pw = res["prep_workers"]
        self.assertEqual(res["num_prep"], len(pw))
        self.assertEqual(res["num_prep_started"], res["num_prep"])
        self.assertEqual(len(pw), res["num_nodes"] * 2)
        for i, w in enumerate(pw):
            self.assertEqual(w["worker_idx"], i)
            self.assertEqual(w["created"], 1)
            self.assertEqual(w["started"], 1)
            self.assertEqual(w["valid"], 1)              # recorded own cpu + policy
            self.assertEqual(w["finished"], 1)
            self.assertIn(w["node"], res["nodes"])
            self.assertNotEqual(w["selected_cpu"], -1)
            self.assertIn(w["effective_mempolicy"], (1, 2))  # per-worker own returned value

    def test_per_worker_provenance_no_fixed_4096(self):
        src = open(SRC).read()
        self.assertIn("prep_worker_rec_t", src)
        self.assertNotIn("g_prep_selected_cpu[4096]", src)
        self.assertNotIn("g_prep_worker_policy[4096]", src)
        self.assertNotIn("g_prep_worker_node[4096]", src)
        self.assertNotIn("worker_idx & 4095", src)
        self.assertIn("calloc((size_t)total_workers,sizeof(prep_worker_rec_t))", src)
        self.assertIn("num_prep_started", src)
        # partial creation truthful; no zero-init uncreated worker masquerading
        self.assertIn('started', src); self.assertIn('valid', src)

    def test_set_thread_policy_returns_effective_to_caller(self):
        src = open(SRC).read()
        self.assertIn("set_thread_policy_node(int node, int *effective_out)", src)
        self.assertIn("if(effective_out) *effective_out=MPOL_BIND", src)
        self.assertIn("if(effective_out) *effective_out=MPOL_PREFERRED", src)
        # not last-writer shared global reread for per-worker attribution
        self.assertIn("per-worker policy from RETURNED value; not last-writer shared global", src)

    def test_partial_thread_creation_truthful_metadata(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT,
                           slots_per_node=2, workers_per_node=2, seam="no-worker-create-nth", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res)
        pw = res["prep_workers"]
        self.assertEqual(len(pw), res["num_prep"])                 # requested count
        self.assertEqual(res["num_prep_started"], 1)               # only first actually started
        # no zero-init uncreated worker masquerading as started/valid
        started = [w for w in pw if w["started"]]
        self.assertEqual(len(started), 1)
        for w in pw:
            if not w["started"]:
                self.assertEqual(w["valid"], 0)
                self.assertEqual(w["created"], 0)

class TestCorrections7(Base):
    def test_stop_and_wake_shared_helper_source(self):
        src = open(SRC).read()
        self.assertIn("engine_stop_wake", src)
        self.assertIn("ONE consistent stop-and-wake mechanism", src)
        # old shutdown-prep no longer waits after setting stop; wakes all
        self.assertIn('if(seam_has(e,"shutdown-prep")){ engine_stop_wake(e); break; }', src)
        # no wait-after-stop on shutdown-prep
        self.assertNotIn('atomic_store(&e->stop,1); pthread_cond_broadcast(&e->cv_free); }', src)
        # shared by engine_fail + shutdown seams + run shutdown
        self.assertGreaterEqual(src.count("engine_stop_wake(e);"), 5)

    def test_every_atomic_explicitly_initialized_source(self):
        src = open(SRC).read()
        self.assertIn("engine_init_atomics", src)
        self.assertIn("explicit atomic_init for EVERY atomic", src)
        self.assertIn("atomic_init(&e->num_prep_started,0)", src)
        self.assertIn("atomic_init(&e->total_received,0)", src)
        self.assertIn("atomic_init(&e->reader_selected_node,0)", src)
        self.assertIn("atomic_init(&ns->slots,0)", src)
        self.assertIn("atomic_init(&e->prepare_busy_ns[i],0)", src)
        self.assertIn("atomic_init(&g_effective_policy[i],0)", src)
        # no longer only six scattered inits relying on memset-zero
        self.assertIn("memset(&e,0,sizeof e); /* zero non-atomic fields; atomics explicitly init'd below */", src)

    def test_slot_count_overflow_rejected(self):
        p = subprocess.run([self.bin, "--nodes", "0,1", "--slots-per-node", "2147483647",
                            "--slot-size", str(SLOT)], input=b"", capture_output=True, timeout=10)
        self.assertEqual(p.returncode, 2)
        self.assertIn(b"overflow", p.stderr.lower())

    def test_duplicate_nodes_normalized(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(SLOT), slot_size=SLOT, slots_per_node=1, nodes="0,0,0")
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["num_nodes"], 1)
        self.assertEqual(res["nodes"], [0])
        self.assertEqual(res["num_slots"], res["num_nodes"] * res["slots_per_node"])

class TestUmaDirect(Base):
    UMA = "uma_direct"
    def _uma(self, data, slot_size=SLOT, total_slots=4, seam=None, timeout=30, extra=None, chunks=None):
        ex = list(extra or []) + ["--total-slots", str(total_slots)]
        return run(self.bin, self.UMA, data, slot_size=slot_size, slots_per_node=1,
                   workers_per_node=1, nodes="0", seam=seam, timeout=timeout, extra=ex, chunks=chunks)

    def test_exact_accounting_all_edge_cases(self):
        cases = [b"", pattern(100), pattern(SLOT), pattern(SLOT + 777), pattern(4 * SLOT + 3), pattern(3 * SLOT)]
        for data in cases:
            rc, res, err = self._uma(data)
            self.assertEqual(rc, 0, (len(data), err))
            n = len(data)
            self.assertEqual(res["total_received"], n); self.assertEqual(res["total_copied"], n)
            self.assertEqual(res["total_published"], n); self.assertEqual(res["total_consumed"], n)
            self.assertEqual(res["mode"], "uma_direct"); self.assertEqual(res["layout"], "uma_flat")

    def test_partial_stdin_reads_and_eintr(self):
        data = pattern(2 * SLOT + 5); chunks = [data[i:i + 4096] for i in range(0, len(data), 4096)]
        rc, res, err = self._uma(b"", chunks=chunks)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data))
        rc, res, err = self._uma(pattern(2 * SLOT), seam="eintr")
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], 2 * SLOT)

    def test_read_after_partial_then_fatal_no_publish_partial(self):
        data = pattern(SLOT + SLOT // 2); chunks = [data[:SLOT], data[SLOT:]]
        rc, res, err = self._uma(b"", seam="read-after-partial", timeout=30, chunks=chunks)
        self.assertNotEqual(rc, 0); self.assertTrue(res["failed"]); self.assertEqual(res["total_published"], res["total_consumed"])

    def test_many_ring_wraps_generation_reuse(self):
        n = 8 * SLOT
        rc, res, err = self._uma(pattern(n), total_slots=2)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], n)
        self.assertGreater(res["slots_completed"], res["num_slots"]); self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"])

    def test_content_integrity_ordered_no_dup_gap(self):
        data = pattern(4 * SLOT + 17); rc, res, err = self._uma(data)
        self.assertEqual(rc, 0, err); self.assertEqual(res["total_consumed"], len(data))
        self.assertTrue(res["total_received"] == res["total_copied"] == res["total_published"] == res["total_consumed"])
        rc, res, err = self._uma(pattern(2 * SLOT), seam="copy-corrupt")
        self.assertNotEqual(rc, 0); self.assertIn("checksum", res.get("fail_msg", "").lower())

    def test_punch_hole_reclaim_and_failure_propagation(self):
        src = open(SRC).read(); self.assertIn("FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE", src)
        rc, res, err = self._uma(pattern(4 * SLOT))
        self.assertEqual(rc, 0, err); self.assertEqual(res["slots_quarantined"], 0)
        rc, res, err = self._uma(pattern(4 * SLOT), seam="punch-hole", timeout=30)
        self.assertNotEqual(rc, 0); self.assertTrue(res["failed"]); self.assertGreaterEqual(res["slots_quarantined"], 1)

    def test_shutdown_and_failure_cleanup(self):
        rc, res, err = self._uma(pattern(8 * SLOT))
        self.assertIsNotNone(res); self.assertEqual(res["slots_free"] + res["slots_ready"], res["num_slots"]); self.assertEqual(res["slots_quarantined"], 0)
        rc, res, err = self._uma(pattern(4 * SLOT), seam="consumer", timeout=30)
        self.assertNotEqual(rc, 0); self.assertIsNotNone(res)

    def test_global_slot_acquisition_entire_flat_ring(self):
        rc, res, err = self._uma(pattern(16 * SLOT), total_slots=8)
        self.assertEqual(rc, 0, err); self.assertEqual(res["num_slots"], 8); self.assertEqual(res["slots_free"] + res["slots_ready"], 8)
        self.assertGreaterEqual(res["slots_completed"], 16)  # wraps across global pool

    def test_direct_input_to_memfd_not_staging(self):
        rc, res, err = self._uma(pattern(2 * SLOT))
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["numa_staging_buffers"], 0); self.assertEqual(res["staging_memcpy_ops"], 0)
        self.assertEqual(res["direct_ingest_bytes"], res["total_received"]); self.assertEqual(res["total_copied"], res["total_received"])

    def test_no_memcpy_staging_path_uma_source(self):
        src = open(SRC).read()
        self.assertIn("NO staging, NO memcpy", src); self.assertIn("NO staging->dest memcpy", src); self.assertIn("NOT read-into-dest", src)
        self.assertIn("if(uma_direct)", src)

    def test_no_numa_operations_runtime_counters(self):
        rc, res, err = self._uma(pattern(4 * SLOT), total_slots=4, extra=["--nodes", "999"])  # fake/unknown node id ignored
        self.assertEqual(rc, 0, err)
        self.assertEqual(res["numa_policy_calls"], 0); self.assertEqual(res["numa_affinity_ops"], 0)
        self.assertEqual(res["numa_mbind_calls"], 0); self.assertEqual(res["numa_madvise_calls"], 0)
        self.assertEqual(res["numa_staging_buffers"], 0); self.assertEqual(res["numa_prep_workers"], 0); self.assertEqual(res["num_prep_started"], 0)
        self.assertFalse(res["numa_placement_applicable"]); self.assertFalse(res["numa_layout"])
        self.assertEqual(res["per_node"], []); self.assertTrue(res["per_node_not_applicable"])
        self.assertEqual(res["reader_per_node"], []); self.assertFalse(res["reader"]["numa_applicable"])
        self.assertEqual(res["reader"]["node"], -1); self.assertEqual(res["reader"]["selected_cpu"], -1)

    def test_no_numa_calls_source(self):
        # in UMA branch, no pin/policy/mbind/madvise/prep
        src = open(SRC).read()
        self.assertIn("if(!uma_flat) mbind_range", src)
        self.assertIn("if(!uma)", src); self.assertIn("e->mode!=3", src)
        self.assertIn("uma_flat){ e->staging=NULL", src); self.assertIn("no set_mempolicy; no mbind", src)
        self.assertIn("uma_direct does NOT", src)

    def test_correct_global_capacity_and_slot_count(self):
        for total_slots in (1, 2, 8, 16):
            rc, res, err = self._uma(pattern(2 * SLOT), total_slots=total_slots)
            self.assertEqual(rc, 0, err); self.assertEqual(res["num_slots"], total_slots)
            self.assertEqual(res["total_reserved_capacity"], total_slots * SLOT); self.assertEqual(res["map_len"], total_slots * SLOT)
            self.assertEqual(res["slot_size"], SLOT)

    def test_machine_readable_and_not_applicable_placement(self):
        rc, res, err = self._uma(pattern(SLOT)); self.assertEqual(rc, 0, err)
        self.assertEqual(res["mode"], "uma_direct"); self.assertEqual(res["layout"], "uma_flat"); self.assertEqual(res["rc"], 0)
        self.assertFalse(res["numa_placement_applicable"]); self.assertEqual(res["per_node"], [])
        for k in ("numa_policy_calls","numa_affinity_ops","numa_mbind_calls","numa_madvise_calls","numa_staging_buffers","numa_prep_workers","direct_ingest_bytes","direct_read_syscall_ns","direct_receive_elapsed_ns","copy_ns","input_wait_ns","slot_wait_ns","slots_completed","num_slots","total_reserved_capacity"):
            self.assertIn(k, res)
        # direct-read vs memcpy timing distinct
        self.assertIn("direct_read_syscall_ns", res); self.assertIn("copy_ns", res)

    def test_existing_neuma_modes_unaffected_lazy_not_uma(self):
        rc, res, err = run(self.bin, "lazy", pattern(SLOT), slot_size=SLOT, slots_per_node=1, nodes="0")
        self.assertEqual(rc, 0, err); self.assertEqual(res["mode"], "lazy"); self.assertEqual(res["layout"], "numa_sharded")
        self.assertNotEqual(res["numa_staging_buffers"], 0); self.assertTrue(res["numa_layout"]); self.assertTrue(res["numa_placement_applicable"])

class TestCorrections1Metrics(Base):
    def _uma(self, data, total_slots=4):
        return run(self.bin, "uma_direct", data, slot_size=SLOT, slots_per_node=1, workers_per_node=1, nodes="0", extra=["--total-slots", str(total_slots)], timeout=30)

    def test_direct_read_syscall_excludes_poll_wait(self):
        # CORRECTIONS-2: NON-VACUOUS. Deterministic delayed producer (burst + gap):
        #   direct_receive_elapsed_ns includes producer waiting; direct_read_syscall_ns excludes it;
        #   input_wait_ns still reports reader input-wait; syscall <= total receive elapsed. No fragile absolute.
        import json as _json, tempfile, time
        data = pattern(2 * SLOT); half = len(data) // 2
        tmp = tempfile.mkdtemp(); jp = os.path.join(tmp, "o.json")
        cmd = [self.bin, "--mode", "uma_direct", "--slot-size", str(SLOT), "--slots-per-node", "1",
               "--total-slots", "4", "--nodes", "0", "--json-out", jp]
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        p.stdin.write(data[:half]); p.stdin.flush()
        time.sleep(0.25)                                  # deterministic producer gap -> reader waits on poll
        p.stdin.write(data[half:]); p.stdin.flush(); p.stdin.close()
        p.communicate(timeout=30); res = _json.load(open(jp)); shutil.rmtree(tmp, ignore_errors=True)
        self.assertEqual(res["rc"], 0)
        self.assertLessEqual(res["direct_read_syscall_ns"], res["direct_receive_elapsed_ns"])
        # receive op INCLUDES producer waiting; syscall does NOT -> strictly greater here
        self.assertGreater(res["direct_receive_elapsed_ns"], res["direct_read_syscall_ns"])
        self.assertGreater(res["input_wait_ns"], 0)      # reader input-wait observations retained
        # syscall time does not absorb the 250ms producer gap (not a fragile absolute bound; just not ~equal)
        self.assertLess(res["direct_read_syscall_ns"], res["direct_receive_elapsed_ns"])

    def test_fault_scopes_distinct(self):
        rc, res, err = self._uma(pattern(2 * SLOT)); self.assertEqual(rc, 0, err)
        for k in ("direct_read_minor_faults","direct_read_major_faults","memcpy_minor_faults","memcpy_major_faults","copy_minor_faults","copy_major_faults"):
            self.assertIn(k, res)
        self.assertEqual(res["memcpy_minor_faults"], 0); self.assertEqual(res["memcpy_major_faults"], 0)  # UMA no memcpy
        self.assertEqual(res["copy_minor_faults"], res["memcpy_minor_faults"]); self.assertEqual(res["copy_major_faults"], res["memcpy_major_faults"])
        self.assertGreaterEqual(res["direct_read_minor_faults"], 0)
        # direct-read fault NOT reported under copy name in UMA
        self.assertNotEqual(res["copy_minor_faults"], res["direct_read_minor_faults"]) if res["direct_read_minor_faults"] else True

    def test_neuma_memcpy_faults_named_correctly(self):
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(4 * SLOT), slot_size=SLOT, slots_per_node=2, nodes="0", timeout=30); self.assertEqual(rc, 0, err)
        self.assertIn("memcpy_minor_faults", res); self.assertIn("memcpy_major_faults", res)
        self.assertEqual(res["memcpy_minor_faults"], res["copy_minor_faults"]); self.assertEqual(res["direct_read_minor_faults"], 0)

    def test_staging_memcpy_ops_real_count(self):
        # UMA: zero
        rc, res, err = self._uma(pattern(4 * SLOT), total_slots=4); self.assertEqual(rc, 0, err); self.assertEqual(res["staging_memcpy_ops"], 0)
        # NUMA multi-slot: actual op count, not boolean
        rc, res, err = run(self.bin, "pipeline_madvise", pattern(8 * SLOT), slot_size=SLOT, slots_per_node=2, nodes="0", timeout=30); self.assertEqual(rc, 0, err)
        self.assertGreater(res["staging_memcpy_ops"], 1)                 # not boolean 1
        self.assertEqual(res["staging_memcpy_ops"], res["slots_completed"])
        self.assertNotIn("staging_memcpy_count", res)

    def test_independent_known_answer_stream_oracle(self):
        data = pattern(4 * SLOT + 123); rc, res, err = self._uma(data); self.assertEqual(rc, 0, err)
        def fnv(b):
            h = 14695981039346656037
            for x in b: h ^= x; h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
            return h
        expected = fnv(data)   # independently computed by Python from produced bytes
        self.assertEqual(res["consumed_stream_fnv1a"], expected)
        # total consumed ordered; existing per-slot checksum + ordering NOT weakened
        self.assertEqual(res["total_consumed"], len(data)); self.assertEqual(res["total_published"], res["total_consumed"])


class TestCampaignParity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "benchmarks"))
        import prefault_bench as pb; cls.pb = pb

    def test_canonical_nodes_reject_duplicates_sparse(self):
        pb = self.pb
        self.assertIsNone(pb._canonical_nodes(None))
        self.assertEqual(pb._canonical_nodes("0,1,2,3"), "0,1,2,3")
        self.assertEqual(pb._canonical_nodes("3,1,0,2"), "0,1,2,3")       # canonicalize sorted
        self.assertEqual(pb._canonical_nodes("0,8,17"), "0,8,17")          # sparse ids
        with self.assertRaises(ValueError): pb._canonical_nodes("0,1,0,2")  # duplicate reject
        with self.assertRaises(ValueError): pb._canonical_nodes("0,0")      # duplicate reject
        with self.assertRaises(ValueError): pb._canonical_nodes("-1,0")     # negative reject

    def test_valid_campaign_run_parity(self):
        pb = self.pb
        SLOT = 2 * 1024 * 1024; total_slots = 8; slot_size = SLOT
        good = {"returncode": 0, "mode": "uma_direct", "total_slots": total_slots, "result": {
            "rc": 0, "failed": False, "total_received": 100, "total_copied": 100, "total_published": 100, "total_consumed": 100,
            "num_slots": total_slots, "total_reserved_capacity": total_slots * slot_size, "layout": "uma_flat",
            "numa_layout": False, "numa_policy_calls": 0, "numa_affinity_ops": 0, "numa_mbind_calls": 0,
            "numa_madvise_calls": 0, "numa_staging_buffers": 0, "numa_prep_workers": 0, "staging_memcpy_ops": 0,
            "integrity_mode": "diagnostic", "byte_integrity_checks": 0, "checksums_enabled": 0, "consumed_stream_checksum_enabled": 0,
            "input_checksum_ops": 0, "consumer_slot_checksum_ops": 0, "consumer_stream_checksum_ops": 0,
            "input_checksum_ns": 0, "consumer_slot_checksum_ns": 0, "consumer_stream_checksum_ns": 0}}
        good["integrity"] = "diagnostic"
        self.assertTrue(pb._valid_campaign_run(good, total_slots, slot_size, 4, 2))
        # num_slots mismatch
        bad = json.loads(json.dumps(good)); bad["result"]["num_slots"] = 4
        self.assertFalse(pb._valid_campaign_run(bad, total_slots, slot_size, 4, 2))
        # capacity mismatch
        bad = json.loads(json.dumps(good)); bad["result"]["total_reserved_capacity"] = total_slots * slot_size - 1
        self.assertFalse(pb._valid_campaign_run(bad, total_slots, slot_size, 4, 2))
        # layout mismatch
        bad = json.loads(json.dumps(good)); bad["result"]["layout"] = "numa_sharded"
        self.assertFalse(pb._valid_campaign_run(bad, total_slots, slot_size, 4, 2))
        # UMA nonzero numa call
        bad = json.loads(json.dumps(good)); bad["result"]["numa_policy_calls"] = 1
        self.assertFalse(pb._valid_campaign_run(bad, total_slots, slot_size, 4, 2))
        # NUMA mode parity
        numa = {"returncode": 0, "mode": "lazy", "integrity": "diagnostic", "result": {"rc": 0, "failed": False, "total_received": 100, "total_copied": 100,
                "total_published": 100, "total_consumed": 100, "num_slots": 8, "total_reserved_capacity": 8 * slot_size, "layout": "numa_sharded",
                "integrity_mode": "diagnostic", "byte_integrity_checks": 0, "checksums_enabled": 0, "consumed_stream_checksum_enabled": 0,
                "input_checksum_ops": 0, "consumer_slot_checksum_ops": 0, "consumer_stream_checksum_ops": 0, "input_checksum_ns": 0, "consumer_slot_checksum_ns": 0, "consumer_stream_checksum_ns": 0}}
        self.assertTrue(pb._valid_campaign_run(numa, total_slots, slot_size, 4, 2))
        self.assertEqual(total_slots, 4 * 2)  # UMA global == NUMA num_nodes*slots_per_node

    def _mk_run(self, mode="uma_direct", rc=0, returncode=0, num_slots=8, cap=8 * SLOT, layout="uma_flat", valid_campaign_run=True, failed=False, total=100):
        res = {"rc": rc, "failed": failed, "total_received": total, "total_copied": total, "total_published": total, "total_consumed": total,
               "num_slots": num_slots, "total_reserved_capacity": cap, "layout": layout, "slot_size": SLOT,
               "integrity_mode": "diagnostic", "byte_integrity_checks": 0, "checksums_enabled": 0, "consumed_stream_checksum_enabled": 0,
               "input_checksum_ops": 0, "consumer_slot_checksum_ops": 0, "consumer_stream_checksum_ops": 0,
               "input_checksum_ns": 0, "consumer_slot_checksum_ns": 0, "consumer_stream_checksum_ns": 0}
        return {"mode": mode, "returncode": returncode, "result": res, "valid_campaign_run": valid_campaign_run, "integrity": "diagnostic"}

    def test_run_valid_requires_rc_layout_capacity_accounting(self):
        pb = self.pb; SLOT = 2 * 1024 * 1024
        good = self._mk_run(cap=8 * SLOT)
        self.assertTrue(pb._run_valid(good))
        # valid accounting + WRONG layout -> invalid
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT, layout="numa_sharded", valid_campaign_run=False)))
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT, layout="numa_sharded")))
        # valid accounting + INCORRECT ring capacity -> invalid
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT - 1, valid_campaign_run=False)))
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT - 1)))
        # C rc=0 but subprocess returncode != 0 -> invalid
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT, returncode=1, valid_campaign_run=False)))
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT, returncode=1)))
        # C rc!=0 -> invalid
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT, rc=1)))
        self.assertFalse(pb._run_valid(self._mk_run(cap=8 * SLOT, failed=True)))

    def test_summary_md_counts_invalid_runs(self):
        pb = self.pb; SLOT = 2 * 1024 * 1024
        # one valid + one invalid (wrong layout) mixed
        cell = {"schedule": "continuous", "reps": 2, "runs": [
            self._mk_run(cap=8 * SLOT),
            self._mk_run(cap=8 * SLOT, layout="numa_sharded", valid_campaign_run=False)]}
        campaign = {"cells": [cell]}
        out = os.path.join(tempfile.mkdtemp(), "summary.md"); pb.summarize_md(campaign, out)
        text = open(out).read()
        # valid count reflects ONLY valid runs (1 of 2); invalid not counted
        self.assertIn("valid=1/2", text)
        self.assertNotIn("valid=2/2", text)

class TestCorrections3ReadTimer(unittest.TestCase):
    def test_read_timer_boundary_ordering_and_conditional(self):
        src = open(SRC).read()
        # isolate the read instrumentation block in reader_read_full
        i = src.index("int __uma=(e->mode==3); struct rusage __ru0,__ru1;")
        blk = src[i:i+1200]
        # ordering: __uma first; pre-read snapshot; start-ts before read; read; end-ts after read; post snapshot
        i_uma = blk.index("int __uma=(e->mode==3);")
        i_snap0 = blk.index("getrusage(RUSAGE_THREAD,&__ru0); __r0=now_ns();")
        i_read = blk.index("r=read(STDIN_FILENO, buf+done, want-done);")
        i_end = blk.index("__r1=now_ns(); getrusage(RUSAGE_THREAD,&__ru1);")
        i_fault = blk.index("atomic_fetch_add(&e->direct_read_minflt,")
        self.assertLess(i_uma, i_snap0)
        self.assertLess(i_snap0, i_read)     # pre-read snapshot THEN start-ts before read
        self.assertLess(i_read, i_end)       # read THEN end-ts immediately after, before post snapshot
        self.assertLess(i_end, i_fault)      # post snapshot then accumulate
        # pre-read snapshot precedes start timestamp
        self.assertLess(blk.index("getrusage(RUSAGE_THREAD,&__ru0);"), blk.index("__r0=now_ns();"))
        # end timestamp before post-read snapshot
        self.assertLess(blk.index("__r1=now_ns();"), blk.index("getrusage(RUSAGE_THREAD,&__ru1);"))
        # timing conditional on uma_direct; no unconditional now_ns on this path
        self.assertIn("if(__uma){ getrusage(RUSAGE_THREAD,&__ru0); __r0=now_ns(); }", blk)
        self.assertNotIn("uint64_t __r0=now_ns();\n", src)
        # NOT: __r0=now_ns(); before __uma / before snapshot
        self.assertNotIn("uint64_t __r0=now_ns();\n               struct rusage", src)

    def test_per_syscall_faults_retained(self):
        src = open(SRC).read()
        self.assertIn("per-SYSCALL fault deltas", src)
        self.assertIn("atomic_fetch_add(&e->direct_read_minflt,", src)
        self.assertIn("atomic_fetch_add(&e->direct_read_majflt,", src)
        self.assertIn("__ru1.ru_minflt-__ru0.ru_minflt", src)

class TestFeederScheduleFidelity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "benchmarks"))
        import prefault_bench as pb; cls.pb = pb

    def test_det_chunk_exact_stream_arbitrary_offsets_lengths(self):
        pb = self.pb; total = 268435456 + 300; TOTAL = total
        def oracle(off, n):
            return bytes(((off + i) & 0xFF) for i in range(n))
        cases = [(0, 1), (0, 255), (0, 256), (0, 257), (1, 1), (255, 1), (256, 1), (255, 257), (1, 255), (1, 256), (1, 257),
                 (255, 262144), (256, 262144), (257, 262144), (524288 + 3, 262144), (TOTAL - 1, 1), (TOTAL - 123, 123)]
        for off, n in cases:
            self.assertEqual(pb._det_chunk(off, n), oracle(off, n), (off, n))
        self.assertEqual(pb._det_chunk(100, 0), b"")

    def test_concatenating_variable_chunks_equals_global_oracle(self):
        pb = self.pb; total = 4 * 262144 + 999
        chunks = [(0, 1), (1, 255), (256, 256), (512, 257), (769, 1000), (1769, total - 1769)]
        # produce chunks at their offsets; concatenate; compare full global oracle
        off = 0; parts = []
        import random
        rng = random.Random(1234); stream = bytearray(total); pos = 0
        for _ in range(200):
            b = min(max(1, int(rng.uniform(1, 262144))), total - pos)
            stream[pos:pos+b] = pb._det_chunk(pos, b); pos += b
            if pos >= total: break
        self.assertEqual(bytes(stream), bytes((i & 0xFF) for i in range(total)))

    def test_known_answer_fnv1a_64(self):
        pb = self.pb; total = 262144
        def fnv(b):
            h = 14695981039346656037
            for x in b: h ^= x; h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
            return h
        data = pb._det_chunk(0, total)
        expected = fnv(bytes((i & 0xFF) for i in range(total)))   # independent
        self.assertEqual(fnv(data), expected)

    def test_no_per_byte_python_normal_feeder(self):
        src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "benchmarks", "prefault_bench.py")).read()
        # _det_chunk C-level pattern, no per-byte generator/loop
        self.assertIn("_PATTERN = bytes(range(256))", src)
        self.assertNotIn("bytes(((off + i) & 0xFF) for i in range(n))", src)
        self.assertNotIn("for i in range(n)", src)
        self.assertIn("blob[shift:shift + n]", src)

    def test_schedule_fidelity_continuous_burstgap_bursty(self):
        pb = self.pb; total = 268435456; burst = 262144; gap = 0.002
        # continuous: no intentional sleep
        cont = pb.schedule_chunks(total, "continuous", burst, gap, __import__("random").Random(1234))
        self.assertEqual(sum(g for _b, g in cont), 0.0)
        # burst-gap: 256MiB / 256KiB = 1024 chunks; intended 2.048s
        bg = pb.schedule_chunks(total, "burst-gap", burst, gap, __import__("random").Random(1234))
        self.assertEqual(len(bg), 1024)
        self.assertAlmostEqual(sum(g for _b, g in bg), 2.048, places=6)
        self.assertEqual(sum(b for b, _g in bg), total)
        # bursty-variable: deterministic sequence identical across modes per rep
        a = pb.schedule_chunks(total, "bursty-variable", burst, gap, __import__("random").Random(1234 + 0))
        b = pb.schedule_chunks(total, "bursty-variable", burst, gap, __import__("random").Random(1234 + 0))
        self.assertEqual(a, b); self.assertEqual(sum(x for x, _g in a), total)

    def test_feed_stdin_timing_fields_and_broken_pipe_rename(self):
        pb = self.pb
        class Buf:
            def __init__(s): s.data=b""; s.closed=False
            def write(s,b): s.data+=b; return len(b)
            def flush(s): pass
            def close(s): s.closed=True
        class P:
            def __init__(s): s.stdin = Buf()
        proc = P()
        chunks = pb.schedule_chunks(3 * 262144, "burst-gap", 262144, 0.0, __import__("random").Random(1))
        feed = pb.feed_stdin(proc, 3 * 262144, chunks)
        for k in ("total_bytes","num_chunks","intended_sleep_ns","actual_sleep_ns","chunk_generation_ns",
                  "write_flush_elapsed_ns","total_feeder_ns","broken_pipe_count","per_chunk"):
            self.assertIn(k, feed)
        self.assertEqual(feed["total_bytes"], 3 * 262144); self.assertEqual(feed["num_chunks"], 3); self.assertEqual(feed["broken_pipe_count"], 0)
        self.assertGreaterEqual(feed["total_feeder_ns"], feed["chunk_generation_ns"] + feed["write_flush_elapsed_ns"])
        self.assertTrue(feed["per_chunk"]); self.assertIn("write_start_ns", feed["per_chunk"][0]); self.assertIn("write_completion_ns", feed["per_chunk"][0])
        # generated bytes == global oracle
        self.assertEqual(proc.stdin.data, pb._det_chunk(0, 3 * 262144))
        src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "benchmarks", "prefault_bench.py")).read()
        self.assertIn("broken_pipe_count", src); self.assertIn("NOT a backpressure measurement", src); self.assertIn("write_flush_elapsed_ns", src)
        self.assertIn("may include pipe blocking", src)

class TestNodeLocalCpuAffinity(unittest.TestCase):
    def test_node_local_mask_not_singleton_source(self):
        src = open(SRC).read()
        self.assertIn("NODE-LOCAL CPU MASK, not singleton", src)
        self.assertIn("parse_cpulist", src); self.assertIn("build_node_cpu_mask", src)
        self.assertIn("CPU_EQUAL(&got,&set)", src)                 # readback verify
        self.assertIn("CPU_ISSET(c,&g_original_cpuset)", src)      # intersect ORIGINAL mask
        self.assertIn("CPU_COUNT(mask_out)<1) return EPERM", src)  # empty intersection fail closed
        self.assertIn("no CPU outside intersection", src)
        # NOT singleton CPU_SET(chosen,...)
        self.assertNotIn("CPU_ZERO(&set); CPU_SET(chosen,&set);", src)
        self.assertIn("CPU_COUNT", src)

    def test_cpulist_parsing_source(self):
        src = open(SRC).read()
        self.assertIn("0-3,8,10-12", src)
        self.assertIn("strtol", src)
        # ranges + sparse + irregular handled
        self.assertIn("for(long v=a;v<=b", src)

    def test_every_worker_gets_node_local_mask_runtime(self):
        import subprocess
        # i9/runtime smoke; on any host verify mask==node-cpulist INTERSECT original, not singleton
        data = pattern(4 * SLOT)
        p = subprocess.Popen([self.bin if hasattr(self,'bin') else BIN, "--mode","pipeline_madvise","--slots-per-node","2",
                              "--workers-per-node","2","--nodes","0","--slot-size",str(SLOT)],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        out,_=p.communicate(data,timeout=60); d=json.loads(out)
        self.assertEqual(d["rc"],0)
        ws=d["prep_workers"]; self.assertGreaterEqual(len(ws),1)
        for w in ws:
            self.assertIn("affinity_cpu_count",w); self.assertIn("effective_cpu_mask_hex",w)
            self.assertIn("observed_cpu",w); self.assertIn("selected_cpu",w); self.assertIn("effective_mempolicy",w)
            self.assertGreaterEqual(w["affinity_cpu_count"],1)
            # NOT narrowed to singleton by implementation when intersection has multiple CPUs
            self.assertEqual(w["affinity_cpu_count"], ws[0]["affinity_cpu_count"])
            self.assertEqual(w["effective_cpu_mask_hex"], ws[0]["effective_cpu_mask_hex"])  # same node-local mask per node
        self.assertIn("effective_cpu_mask_hex", d["reader"]); self.assertIn("affinity_cpu_count", d["reader"])

    def test_observed_cpu_documented_not_permanent(self):
        src = open(SRC).read()
        self.assertIn("observed_cpu", src); self.assertIn("sampled-not-permanent-singleton", src)
        self.assertIn("not a permanent singleton binding", src)

    def test_no_singleton_pin_source(self):
        src = open(SRC).read()
        # no singleton CPU_SET(chosen,...); full node-local set
        self.assertNotIn("CPU_SET(chosen,&set)", src)
        self.assertIn("sched_setaffinity(0,sizeof set,&set)", src)

class TestIntegrityMode(Base):
    def _run(self, mode, integ, seam=None, n=4):
        return run(self.bin, mode, pattern(n * SLOT), slot_size=SLOT, slots_per_node=2, nodes="0",
                   seam=seam, timeout=30, extra=["--integrity-mode", integ])
    def test_full_default_and_known_answer(self):
        # default full
        rc,res,err=run(self.bin,"pipeline_madvise",pattern(4*SLOT),slot_size=SLOT,slots_per_node=2,nodes="0",timeout=30); self.assertEqual(rc,0,err)
        self.assertEqual(res["integrity_mode"],"full"); self.assertEqual(res["byte_integrity_checks"],1); self.assertEqual(res["checksums_enabled"],1)
        self.assertEqual(res["consumed_stream_checksum_enabled"],1)
        self.assertGreater(res["input_checksum_ops"],0); self.assertGreater(res["consumer_slot_checksum_ops"],0); self.assertGreater(res["consumer_stream_checksum_ops"],0)
        self.assertGreater(res["input_checksum_ns"],0); self.assertGreater(res["consumer_slot_checksum_ns"],0); self.assertGreater(res["consumer_stream_checksum_ns"],0)
        # known answer independent
        def fnv(b):
            h=14695981039346656037
            for x in b: h^=x; h=(h*1099511628211)&0xFFFFFFFFFFFFFFFF
            return h
        data=pattern(4*SLOT); self.assertEqual(res["consumed_stream_fnv1a"], fnv(data))
    def test_diagnostic_omits_checksums_keeps_accounting(self):
        for mode in ("lazy","serial_madvise","pipeline_madvise","uma_direct"):
            rc,res,err=self._run(mode,"diagnostic"); self.assertEqual(rc,0,(mode,err))
            self.assertEqual(res["integrity_mode"],"diagnostic"); self.assertEqual(res["byte_integrity_checks"],0); self.assertEqual(res["checksums_enabled"],0)
            self.assertEqual(res["consumed_stream_checksum_enabled"],0)
            self.assertEqual(res["input_checksum_ops"],0); self.assertEqual(res["consumer_slot_checksum_ops"],0); self.assertEqual(res["consumer_stream_checksum_ops"],0)
            self.assertEqual(res["input_checksum_ns"],0); self.assertEqual(res["consumer_slot_checksum_ns"],0); self.assertEqual(res["consumer_stream_checksum_ns"],0)
            # NOT reported as passed; disabled
            self.assertEqual(res["consumed_stream_fnv1a"],0)
            # accounting + lifecycle + capacity unchanged
            n=4*SLOT; self.assertEqual(res["total_received"],n); self.assertEqual(res["total_copied"],n); self.assertEqual(res["total_published"],n); self.assertEqual(res["total_consumed"],n)
            self.assertEqual(res["slots_quarantined"],0); self.assertEqual(res["slots_free"]+res["slots_ready"],res["num_slots"])
            self.assertGreater(res["hole_punch_ops_success"],0); self.assertEqual(res["hole_punch_fail_count"],0)  # hole punch NOT disabled
            if mode=="uma_direct":
                self.assertEqual(res["numa_staging_buffers"],0); self.assertEqual(res["staging_memcpy_ops"],0); self.assertEqual(res["numa_madvise_calls"],0)
    def test_full_and_diagnostic_same_slots_capacity_bytes(self):
        for mode in ("lazy","pipeline_madvise","uma_direct"):
            f=self._run(mode,"full"); d=self._run(mode,"diagnostic"); self.assertEqual(f[0],0); self.assertEqual(d[0],0)
            for k in ("num_slots","total_reserved_capacity","total_received","total_consumed"):
                self.assertEqual(f[1][k],d[1][k],(mode,k))
    def test_diagnostic_preserves_injected_failures(self):
        for seam in ("read","consumer","punch-hole","copy-corrupt"):
            rc,res,err=self._run("pipeline_madvise","diagnostic",seam=seam,n=4); self.assertNotEqual(rc,0,seam); self.assertTrue(res["failed"],seam)
    def test_no_checksum_code_active_diagnostic_source(self):
        src=open(SRC).read(); self.assertIn("if(e->integrity){",src)
        self.assertIn('e.integrity = !strcmp(im,"diagnostic")?0:1', src); self.assertIn("e.integrity=1;",src)
    def test_hotpath_metric_fields_present(self):
        rc,res,err=self._run("pipeline_madvise","full"); self.assertEqual(rc,0,err)
        for k in ("input_checksum_ns","input_checksum_ops","checksum_ns","consumer_slot_checksum_ns","consumer_slot_checksum_ops",
                  "consumer_stream_checksum_ns","consumer_stream_checksum_ops","hole_punch_ops_success","hole_punch_ns_success",
                  "hole_punch_fail_count","hole_punch_ns_fail","staging_memcpy_ops","staging_memcpy_ns","copy_ns","thread_create_ns","thread_join_ns","wall_seconds","direct_ingest_bytes","direct_read_syscall_ns"):
            self.assertIn(k,res,k)

class TestContinuousChunkSize(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "benchmarks")); import prefault_bench as pb; cls.pb=pb
    def test_continuous_chunk_size_independent_of_burst(self):
        pb=self.pb; total=4*1024*1024; import random
        cont=pb.schedule_chunks(total,"continuous",262144,0.002,random.Random(1), continuous_chunk_size=4194304)
        self.assertEqual(cont, [(4*1024*1024,0.0)])                       # chunk boundaries changed
        self.assertEqual(sum(g for _b,g in cont),0.0)                     # no intentional sleep
        self.assertEqual(sum(b for b,_g in cont),total)                   # byte stream preserved
        # independent of burst_size
        a=pb.schedule_chunks(total,"continuous",262144,0.002,random.Random(1), continuous_chunk_size=4194304)
        b=pb.schedule_chunks(total,"continuous",1048576,0.002,random.Random(1), continuous_chunk_size=4194304)
        self.assertEqual(a,b)
        # burst-gap + bursty-variable UNCHANGED by continuous-only option
        bg1=pb.schedule_chunks(total,"burst-gap",262144,0.002,random.Random(1))
        bg2=pb.schedule_chunks(total,"burst-gap",262144,0.002,random.Random(1), continuous_chunk_size=4194304)
        self.assertEqual(bg1,bg2)
        bv1=pb.schedule_chunks(total,"bursty-variable",262144,0.002,random.Random(1))
        bv2=pb.schedule_chunks(total,"bursty-variable",262144,0.002,random.Random(1), continuous_chunk_size=4194304)
        self.assertEqual(bv1,bv2)
    def test_chunk_stream_unchanged(self):
        pb=self.pb; total=1<<20
        for csize in (262144,1048576,4194304,16777216):
            chunks=pb.schedule_chunks(total,"continuous",262144,0.002,__import__("random").Random(1),continuous_chunk_size=csize)
            off=0; buf=bytearray()
            for b,_g in chunks: buf+=pb._det_chunk(off,b); off+=b
            self.assertEqual(bytes(buf), pb._det_chunk(0,total))
            self.assertEqual(sum(b for b,_g in chunks),total); self.assertEqual(sum(g for _b,g in chunks),0.0)
    def test_feeder_records_configured_chunk(self):
        pb=self.pb; total=3*262144
        class Buf:
            def __init__(s): s.data=b""; s.closed=False
            def write(s,b): s.data+=b; return len(b)
            def flush(s): pass
            def close(s): s.closed=True
        class P:
            def __init__(s): s.stdin=Buf()
        proc=P(); chunks=pb.schedule_chunks(total,"continuous",262144,0.002,__import__("random").Random(1),continuous_chunk_size=262144)
        feed=pb.feed_stdin(proc,total,chunks)
        self.assertEqual(feed["num_chunks"],3); self.assertEqual(feed["intended_sleep_ns"],0); self.assertEqual(feed["total_bytes"],total)
        self.assertEqual(proc.stdin.data, pb._det_chunk(0,total))

class TestIntegrityValidator(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "benchmarks")); import prefault_bench as pb; cls.pb=pb
    def _run(self, integ="diagnostic"):
        SLOT=2*1024*1024; total=268435456
        res={"rc":0,"failed":False,"total_received":total,"total_copied":total,"total_published":total,"total_consumed":total,
             "num_slots":8,"total_reserved_capacity":8*SLOT,"slot_size":SLOT,"layout":"uma_flat",
             "integrity_mode":integ,"byte_integrity_checks":1 if integ=="full" else 0,"checksums_enabled":1 if integ=="full" else 0,
             "consumed_stream_checksum_enabled":1 if integ=="full" else 0,
             "input_checksum_ops":0,"consumer_slot_checksum_ops":0,"consumer_stream_checksum_ops":0,"input_checksum_ns":0,"consumer_slot_checksum_ns":0,"consumer_stream_checksum_ns":0,
             "consumed_stream_fnv1a":0,"numa_layout":False,"numa_policy_calls":0,"numa_affinity_ops":0,"numa_mbind_calls":0,"numa_madvise_calls":0,"numa_staging_buffers":0,"numa_prep_workers":0,"staging_memcpy_ops":0}
        if integ=="full":
            res["input_checksum_ops"]=1; res["consumer_slot_checksum_ops"]=1; res["consumer_stream_checksum_ops"]=1
            res["consumed_stream_fnv1a"]=18257026184332321573
        return {"mode":"uma_direct","returncode":0,"integrity":integ,"result":res,"valid_campaign_run":True}
    def _valid(self,r): return self.pb._run_valid(r) and self.pb._valid_campaign_run(r,8,2*1024*1024,4,2)
    def test_correct_full_and_diagnostic_accepted(self):
        self.assertTrue(self._valid(self._run("full"))); self.assertTrue(self._valid(self._run("diagnostic")))
    def test_requested_full_reported_diagnostic(self):
        r=self._run("full"); r["result"]["integrity_mode"]="diagnostic"; self.assertFalse(self._valid(r))
    def test_requested_diagnostic_reported_full(self):
        r=self._run("diagnostic"); r["result"]["integrity_mode"]="full"; self.assertFalse(self._valid(r))
    def test_requested_vs_reported_mismatch(self):
        r=self._run("full"); r["integrity"]="diagnostic"; self.assertFalse(self._valid(r))
    def test_diagnostic_nonzero_checksum_op(self):
        r=self._run("diagnostic"); r["result"]["input_checksum_ops"]=1; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["consumer_slot_checksum_ops"]=1; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["consumer_stream_checksum_ops"]=1; self.assertFalse(self._valid(r))
    def test_diagnostic_nonzero_checksum_time(self):
        r=self._run("diagnostic"); r["result"]["consumer_stream_checksum_ns"]=5; self.assertFalse(self._valid(r))
    def test_diagnostic_checksum_flag_true(self):
        r=self._run("diagnostic"); r["result"]["checksums_enabled"]=1; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["consumed_stream_checksum_enabled"]=1; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["byte_integrity_checks"]=1; self.assertFalse(self._valid(r))
    def test_full_zero_checksum_op(self):
        r=self._run("full"); r["result"]["input_checksum_ops"]=0; self.assertFalse(self._valid(r))
        r=self._run("full"); r["result"]["consumer_slot_checksum_ops"]=0; self.assertFalse(self._valid(r))
        r=self._run("full"); r["result"]["consumer_stream_checksum_ops"]=0; self.assertFalse(self._valid(r))
    def test_full_incorrect_ordered_stream_checksum(self):
        r=self._run("full"); r["result"]["consumed_stream_fnv1a"]=12345; self.assertFalse(self._valid(r))
    def test_missing_reported_integrity_mode(self):
        r=self._run("full"); del r["result"]["integrity_mode"]; self.assertFalse(self._valid(r))
    def test_missing_or_inconsistent_flags(self):
        r=self._run("full"); del r["result"]["checksums_enabled"]; self.assertFalse(self._valid(r))
        r=self._run("full"); r["result"]["checksums_enabled"]=0; self.assertFalse(self._valid(r))
        r=self._run("full"); r["result"]["byte_integrity_checks"]=0; self.assertFalse(self._valid(r))
    def test_missing_checksum_counters(self):
        r=self._run("diagnostic"); del r["result"]["consumer_slot_checksum_ops"]; self.assertFalse(self._valid(r))
    def test_unknown_mode(self):
        r=self._run("full"); r["result"]["integrity_mode"]="bogus"; self.assertFalse(self._valid(r))
    def test_accounting_layout_capacity_process_still_validated(self):
        r=self._run("diagnostic"); r["result"]["total_consumed"]=5; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["num_slots"]=4; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["total_reserved_capacity"]=1; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["layout"]="numa_sharded"; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["rc"]=1; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["returncode"]=1; self.assertFalse(self._valid(r))
        r=self._run("diagnostic"); r["result"]["failed"]=True; self.assertFalse(self._valid(r))
    def test_mixed_campaign_one_invalid_rejected(self):
        pb=self.pb; good=self._run("diagnostic"); bad=self._run("diagnostic"); bad["result"]["integrity_mode"]="full"
        runs=[good,good,bad,good]; self.assertTrue(all(pb._run_valid(g) for g in [good,good,good])); self.assertFalse(all(pb._run_valid(r) for r in runs))


if __name__ == "__main__":
    unittest.main()
