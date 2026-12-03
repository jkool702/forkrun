#!/usr/bin/env python3
"""WO-NUMA-PREFAULT-FAA-SHARED-MEMFD-ARCHITECTURE-CONFORMANCE-1
Prove ONE shared memfd destination (not per-node), same identity for every
executor + consumer, global offsets, no assembly. Would FAIL on per-node memfd."""
import json, os, shutil, subprocess, sys, tempfile, unittest

HERE = os.path.dirname(os.path.abspath(__file__)); PKG = os.path.dirname(HERE); BIN = os.path.join(PKG, "distributed_faa")
PG = 4096

def build(): subprocess.run(["make", "-C", PKG], capture_output=True); return BIN
def pattern(n): return bytes((i & 0xFF) for i in range(n))
def fnv1a(data, h=14695981039346656037):
    for b in data: h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h

def run(bin_path, mode="pwrite", prep="lazy", data=b"", claim="256K", nodes="0,1,2,3", seam=None, extra=None, timeout=60, chunks=None):
    cmd = [bin_path, "--mode", mode, "--prep", prep, "--claim-size", claim, "--nodes", nodes]
    if seam: cmd += ["--seam", seam]
    if extra: cmd += extra
    tmp = tempfile.mkdtemp(); jp = os.path.join(tmp, "o.json"); cmd += ["--json-out", jp]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if chunks is None: out, err = p.communicate(data, timeout=timeout)
    else:
        for c in chunks:
            try: p.stdin.write(c); p.stdin.flush()
            except BrokenPipeError: break
        try: p.stdin.close()
        except BrokenPipeError: pass
        out, err = p.communicate(timeout=timeout); err = err or b""
    res = json.load(open(jp)) if os.path.exists(jp) else None; shutil.rmtree(tmp, ignore_errors=True)
    return p.returncode, res, err.decode("utf-8", "replace")

class Base(unittest.TestCase):
    @classmethod
    def setUpClass(cls): cls.bin = build()

DISTRIBUTED = ["pwrite_lazy", "pwrite_serial_madvise", "pwrite_pipeline_madvise", "mmap_lazy", "mmap_serial_madvise", "mmap_pipeline_madvise"]

class TestSharedMemfd(Base):
    def _run(self, fam, data, claim="256K", nodes="0,1,2,3", **kw):
        mode, prep = fam.split("_", 1); prep = prep if prep != "serial_madvise" else "serial_madvise"
        for p in ("lazy", "serial_madvise", "pipeline_madvise"):
            if fam.endswith("_" + p): mode = fam[:-(len(p) + 1)]; prep = p; break
        return run(self.bin, mode, prep, data, claim, nodes=nodes, **kw)

    def test_exactly_one_dest_memfd_per_instance(self):
        for fam in DISTRIBUTED:
            rc, res, err = self._run(fam, pattern(262144 * 4 + 7)); self.assertEqual(rc, 0, (fam, err))
            self.assertEqual(res["memfd_create_count"], 1, fam); self.assertEqual(res["dest_memfd_count"], 1, fam); self.assertEqual(res["dest_fstat_ok"], 1)

    def test_one_dest_memfd_as_node_count_increases(self):
        for nodes in ("0", "0,1", "0,1,2", "0,1,2,3"):
            rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 4 + 1), "256K", nodes=nodes)
            self.assertEqual(rc, 0, err); self.assertEqual(res["memfd_create_count"], 1); self.assertEqual(res["dest_memfd_count"], 1); self.assertEqual(res["num_nodes"], len(nodes.split(",")))

    def test_all_executors_and_consumer_same_memfd_identity(self):
        rc, res, err = run(self.bin, "mmap", "pipeline_madvise", pattern(262144 * 8 + 3), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err)
        self.assertTrue(res["single_shared_memfd"]); self.assertTrue(res["all_executors_same_memfd"]); self.assertTrue(res["consumer_same_memfd"])
        self.assertTrue(res["dest_fstat_ok"]); self.assertIn("dest_st_dev", res); self.assertIn("dest_st_ino", res); self.assertNotIn("per_node_memfd", res)
        # no per-node memfd identities
        self.assertEqual(res["memfd_create_count"], 1)

    def test_no_per_node_memfd_all_families(self):
        for fam in DISTRIBUTED:
            rc, res, err = self._run(fam, pattern(262144 * 4 + 1), nodes="0,1,2,3"); self.assertEqual(rc, 0, err)
            self.assertTrue(res["no_per_node_memfd"], fam); self.assertEqual(res["memfd_create_count"], 1, fam)

    def test_injected_per_node_memfd_rejected(self):
        rc, res, err = run(self.bin, "pwrite", "lazy", pattern(262144 * 4 + 1), "256K", nodes="0,1,2,3", seam="per-node-memfd")
        self.assertNotEqual(rc, 0); self.assertTrue(res is None or res.get("failed", True))

    def test_no_post_ingest_assembly_or_dest_to_dest_copy(self):
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", pattern(262144 * 8 + 1), "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err); self.assertTrue(res["no_post_ingest_assembly"]); self.assertTrue(res["no_dest_to_dest_copy"]); self.assertTrue(res["staging_is_temporary"])

    def test_distinct_executors_disjoint_global_offsets(self):
        # claims from different nodes -> distinct disjoint global ranges; offset(i)=i*Q
        data = pattern(262144 * 16 + 9); Q = 262144
        rc, res, err = run(self.bin, "pwrite", "pipeline_madvise", data, "256K", nodes="0,1,2,3", chunks=[data[i:i+997] for i in range(0, len(data), 997)])
        self.assertEqual(rc, 0, err)
        log = res["claims_log"]; self.assertTrue(log)
        ranges = sorted([(c["input_off"], c["input_off"] + c["len"]) for c in log]); 
        # no overlap + no dup + ordered coverage [0,total]
        for i in range(1, len(ranges)): self.assertGreaterEqual(ranges[i][0], ranges[i-1][1])
        self.assertEqual(ranges[0][0], 0); self.assertEqual(ranges[-1][1], len(data))
        # offset(i)=i*Q for claim index
        for c in log: self.assertEqual(c["input_off"], c["claim_index"] * Q)
        # different executors present
        nodes_seen = set(c["node_id"] for c in log); self.assertGreater(len(nodes_seen), 1)
        # disjoint correctly-assigned
        starts = sorted(c["input_off"] for c in log); self.assertEqual(len(starts), len(set(starts)))

    def test_resulting_shared_mapping_global_order_exact_bytes(self):
        # consumer ordered + full-integrity known answer; resulting shared memfd global order
        data = pattern(262144 * 10 + 12345); exp = fnv1a(data)
        for fam in DISTRIBUTED:
            rc, res, err = self._run(fam, data, nodes="0,1,2,3", extra=["--integrity-mode", "full"]); self.assertEqual(rc, 0, (fam, err))
            self.assertEqual(res["consumed_stream_fnv1a"], exp, fam); self.assertEqual(res["total_received"], len(data)); self.assertEqual(res["total_consumed"], len(data)); self.assertEqual(res["overlap_claims"], 0); self.assertEqual(res["missing_claims"], 0); self.assertEqual(res["duplicate_claims"], 0)
            self.assertTrue(res["consumer_same_memfd"]); self.assertTrue(res["single_shared_memfd"])

    def test_consumer_same_memfd_single_mapping(self):
        rc, res, err = run(self.bin, "mmap", "lazy", pattern(262144 * 4 + 1), "256K", nodes="0,1")
        self.assertEqual(rc, 0, err); self.assertTrue(res["consumer_same_memfd"]); self.assertTrue(res["dest_map_offset_zero"]); self.assertEqual(res["memfd_create_count"], 1)

if __name__ == "__main__": unittest.main()

class TestContiguousGlobalSharding(Base):
    def test_contiguous_global_offsets_ordered(self):
        # offset(i)=i*Q; contiguous ordered coverage [0,total); disjoint; production sharding shape
        Q = 262144; data = pattern(Q * 8 + 100)
        rc, res, err = run(self.bin, "pwrite", "lazy", data, "256K", nodes="0,1,2,3")
        self.assertEqual(rc, 0, err); log = sorted(res["claims_log"], key=lambda c: c["claim_index"]); self.assertTrue(log)
        for i, c in enumerate(log):
            self.assertEqual(c["claim_index"], i); self.assertEqual(c["input_off"], i * Q); self.assertEqual(c["physical_slot_offset"], (c["physical_slot_id"] * Q))
            if i > 0: self.assertEqual(c["input_off"], log[i-1]["input_off"] + log[i-1]["len"])
        self.assertEqual(log[0]["input_off"], 0); self.assertEqual(log[-1]["input_off"] + log[-1]["len"], len(data))
