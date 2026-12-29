"""DPL logical-shard overcommit regression (WO-DPL-LOGICAL-SHARD-OVERRUN).

DPL must support more logical shards than physical NUMA nodes.  The
reported failure was 8 logical shards over 4 physical nodes: both Bash
and Python DPL aborted (workers failed without recovery, ingest report
``failed=1``) while legacy passed.

Root cause was not topology or placement: each executor allocates one
terminal out-of-range claim index (it checks ``raw_off >= total_known``
AFTER the FAA) before breaking, and the sized-file claim array added
only a fixed +4 slack.  With 8 executors over 9 claims the 17th
allocation hit ``capacity=16``, ``fr_dist_alloc_claim`` returned
``FR_DIST_CLAIM_NONE`` and the executor called ``fr_dist_fail``.
The fix sizes the array with one terminal slot per executor.

This module pins:

* focused logical->physical mapping under L>P, L==P, duplicate explicit
  maps, and sparse/non-contiguous physical node IDs (synthetic sysfs
  via monkeypatch -- NOT physical locality evidence);
* end-to-end 8-logical-over-4-physical exact output and completion on
  both Python and Bash DPL, including the exact pre-fix boundary
  (9 claims, 8 executors, q=65536);
* ``numa_blind`` retains logical sharding/output while skipping memory
  policy and affinity;
* each logical shard (including shards 4..7 sharing physical 0..3) can
  independently own and complete work;
* legacy 8-over-4 control still passes.
"""

import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python"))
_SUBSTRATE = REPO / "python" / "forkrun" / "libforkrun_python.so"
_FRUN = REPO / "frun.bash"

_Q = 65536
# 9 claims, 8 executors: old capacity = max(9 + 4, 16) = 16;
# 9 real + 8 terminal allocations = 17 > 16 -> deterministic abort.
_CLAIMS = 9


def _make_corpus(q=_Q, claims=_CLAIMS):
    target = q * claims
    line = b"record-%08d-abcdefghijklmnopqrstuvwxyz\n"
    out = bytearray()
    i = 0
    while len(out) < target:
        chunk = line % i
        out.extend(chunk[:target - len(out)])
        i += 1
    return bytes(out)


def _echo(batch):
    return bytes(batch.data)


def _overcommit_mapping(logical=8, physical_cap=4):
    """Explicit deterministic map: `logical` shards over up to
    `physical_cap` online physical IDs (the 8-over-4 shape on a
    4-node host; degrades only if the host has fewer physical IDs)."""
    from forkrun._numa import detect_numa_nodes

    online = detect_numa_nodes()
    phys = online[:min(physical_cap, len(online))] or [0]
    return ",".join(str(phys[i % len(phys)]) for i in range(logical))


def _read_report(path):
    with open(path) as fh:
        return json.load(fh)


class TestDplLogicalPhysicalMapping(unittest.TestCase):
    """Focused mapping tests.  Synthetic topology only -- no physical
    locality claim."""

    def _patch_topo(self, online):
        def fake_cpus(nid):
            return [int(nid) * 2, int(nid) * 2 + 1]

        return (
            mock.patch("forkrun._numa.detect_numa_nodes",
                       return_value=list(online)),
            mock.patch("forkrun._numa.get_node_cpus", side_effect=fake_cpus),
        )

    def test_eight_logical_over_four_physical(self):
        from forkrun._numa import build_numa_map

        online = [0, 1, 2, 3]
        p1, p2 = self._patch_topo(online)
        with p1, p2:
            m, n, cpus = build_numa_map("@8")
            again = build_numa_map("@8")
        self.assertEqual(n, 8)
        self.assertEqual(m, "0,1,2,3,0,1,2,3")
        self.assertEqual(again, (m, n, cpus))
        self.assertEqual(len(cpus), 8)
        ids = [int(x) for x in m.split(",")]
        self.assertEqual(len(ids), 8)                  # no logical shard dropped
        self.assertTrue(all(x in online for x in ids))
        self.assertEqual(ids, [online[i % len(online)] for i in range(8)])
        # Multiple logical shards map to the same physical node.
        self.assertGreater(max(ids.count(x) for x in set(ids)), 1)
        self.assertEqual(set(ids), set(online))

    def test_sparse_non_contiguous_physical_ids(self):
        from forkrun._numa import build_numa_map

        online = [0, 2, 5]
        p1, p2 = self._patch_topo(online)
        with p1, p2:
            m, n, cpus = build_numa_map("@8")
            again = build_numa_map("@8")
        ids = [int(x) for x in m.split(",")]
        self.assertEqual(n, 8)
        self.assertEqual(ids, [0, 2, 5, 0, 2, 5, 0, 2])
        self.assertTrue(all(x in online for x in ids))
        self.assertEqual(set(ids), set(online))
        self.assertEqual(len(cpus), 8)
        self.assertEqual((m, n, cpus), again)

    def test_eight_logical_over_eight_physical(self):
        from forkrun._numa import build_numa_map

        online = [0, 3, 4, 6, 7, 8, 11, 13]
        p1, p2 = self._patch_topo(online)
        with p1, p2:
            m, n, _ = build_numa_map("@8")
        self.assertEqual(n, 8)
        self.assertEqual([int(x) for x in m.split(",")], online)

    def test_explicit_duplicate_mapping_preserves_logical_count(self):
        from forkrun._numa import build_numa_map

        online = [0, 2, 5]
        spec = "0,2,5,0,2,5,0,2"
        p1, p2 = self._patch_topo(online)
        with p1, p2:
            m, n, cpus = build_numa_map(spec)
        self.assertEqual(n, 8)
        self.assertEqual(m, spec)
        self.assertEqual(len(cpus), 8)
        self.assertTrue(all(int(x) in online for x in m.split(",")))


@unittest.skipUnless(_SUBSTRATE.exists(), "substrate not built")
class TestDplOvercommitPython(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-overcommit-py-")
        cls.data = _make_corpus()
        cls.src = os.path.join(cls._tmp, "in.bin")
        with open(cls.src, "wb") as fh:
            fh.write(cls.data)
        cls.map_str = _overcommit_mapping(8, 4)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def _run_map(self, nodes, *, dpl=True, workers=8, q=_Q, **kw):
        import forkrun

        fd, report = tempfile.mkstemp(dir=self._tmp, prefix="report-",
                                      suffix=".json")
        os.close(fd)
        prev = os.environ.get("FORKRUN_NUMA_INGEST_REPORT")
        os.environ["FORKRUN_NUMA_INGEST_REPORT"] = report
        try:
            if dpl:
                kw.setdefault("dpl", True)
                kw.setdefault("dpl_q", str(q))
            out = forkrun.map(_echo, self.src, nodes=nodes, workers=workers,
                              order="index", **kw)
            got = b"".join(bytes(x) for x in out)
        finally:
            if prev is None:
                os.environ.pop("FORKRUN_NUMA_INGEST_REPORT", None)
            else:
                os.environ["FORKRUN_NUMA_INGEST_REPORT"] = prev
        rep = None
        if dpl and os.path.exists(report):
            try:
                rep = _read_report(report)
            except (OSError, ValueError):
                rep = None
        return got, rep

    def _assert_complete_report(self, rep, executors, n_claims=_CLAIMS,
                                node_ids=None):
        self.assertIsNotNone(rep, "DPL ingest report missing")
        self.assertEqual(rep["executor_count"], executors)
        self.assertEqual(rep["num_nodes"], executors)
        self.assertEqual(rep["total_claims"], n_claims)
        self.assertEqual(rep["total_acquired"], len(self.data))
        self.assertEqual(rep["total_materialized"], len(self.data))
        self.assertEqual(rep["total_write_failures"], 0)
        self.assertEqual(rep["cancelled"], 0)
        self.assertEqual(rep["failed"], 0)
        self.assertIs(rep["one_shared_memfd"], True)
        self.assertIs(rep["no_mbind"], True)
        self.assertIs(rep["no_per_claim_policy"], True)
        self.assertIs(rep["pwrite_lazy"], True)
        self.assertIs(rep["ordered_input_acquisition"], True)
        self.assertIs(rep["ordered_publication"], True)
        self.assertEqual(len(rep["nodes"]), executors)
        expected_nodes = (list(node_ids) if node_ids is not None
                          else list(range(executors)))
        self.assertEqual(sorted(n["node"] for n in rep["nodes"]),
                         sorted(expected_nodes))
        for nd in rep["nodes"]:
            self.assertEqual(nd["started"], 1)
            self.assertEqual(nd["write_failures"], 0)
        self.assertEqual(
            sum(n["claims_acquired"] for n in rep["nodes"]), n_claims)
        self.assertEqual(
            sum(n["bytes_materialized"] for n in rep["nodes"]),
            len(self.data))

    def test_python_8_over_4_exact(self):
        got, rep = self._run_map(self.map_str)
        self.assertEqual(got, self.data)
        self._assert_complete_report(rep, 8)
        self.assertEqual(rep["placement_mode"], "numa-aware")
        self.assertEqual(rep["set_mempolicy_attempts_total"], 8)

    def test_python_at8_syntax_exact(self):
        # The exact user-facing syntax from the reported failure
        # (`--nodes=@8` / nodes="@8"); on a 4-node host this is the
        # 8-over-4 map, on other hosts it still exercises 8 logical
        # shards (L==P on an 8-node host, overcommit below that).
        got, rep = self._run_map("@8")
        self.assertEqual(got, self.data)
        self._assert_complete_report(rep, 8)

    def test_python_8_over_4_numa_blind_exact(self):
        got, rep = self._run_map(self.map_str, dpl_numa_blind=True)
        self.assertEqual(got, self.data)
        self._assert_complete_report(rep, 8)
        self.assertEqual(rep["placement_mode"], "numa-blind")
        self.assertEqual(rep["set_mempolicy_attempts_total"], 0)
        self.assertEqual(rep["set_mempolicy_success_total"], 0)
        for nd in rep["nodes"]:
            self.assertEqual(nd["set_mempolicy_calls"], 0)
            self.assertEqual(nd["affinity_ok"], 0)
            self.assertEqual(nd["mempolicy_ok"], 0)

    def test_python_4_over_4_baseline_exact(self):
        got, rep = self._run_map(_overcommit_mapping(4, 4))
        self.assertEqual(got, self.data)
        self._assert_complete_report(rep, 4)
        self.assertEqual(rep["placement_mode"], "numa-aware")

    def test_each_logical_shard_independent_when_sharing_physical(self):
        # Global logical space is 8; run each logical shard alone
        # (selected via dpl_nodes) over the 8-over-4 map.  Shards 4..7
        # share physical 0..3 but must each independently own and
        # complete the whole workload.
        for shard in range(8):
            with self.subTest(shard=shard):
                got, rep = self._run_map(self.map_str,
                                         dpl_nodes=str(shard))
                self.assertEqual(got, self.data)
                self._assert_complete_report(rep, 1, node_ids=[shard])
                self.assertEqual(rep["nodes"][0]["node"], shard)

    def test_python_legacy_8_over_4_control(self):
        got, _ = self._run_map(self.map_str, dpl=False)
        self.assertEqual(got, self.data)


@unittest.skipUnless(_FRUN.exists(), "frun.bash not present")
class TestDplOvercommitBash(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="dpl-overcommit-bash-")
        cls.data = _make_corpus()
        cls.src = os.path.join(cls._tmp, "in.bin")
        with open(cls.src, "wb") as fh:
            fh.write(cls.data)
        cls.map_str = _overcommit_mapping(8, 4)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def _run_frun(self, nodes, *, dpl, blind=False, workers=8, q=_Q):
        fd, report = tempfile.mkstemp(dir=self._tmp, prefix="report-",
                                      suffix=".json")
        os.close(fd)
        env = dict(os.environ)
        env.pop("FORKRUN_NUMA_BLIND", None)
        if dpl:
            env["FORKRUN_NUMA_INGEST"] = "distributed-pwrite-lazy"
            env["FORKRUN_NUMA_INGEST_CLAIM"] = str(q)
            env["FORKRUN_NUMA_INGEST_REPORT"] = report
        else:
            for key in ("FORKRUN_NUMA_INGEST", "FORKRUN_NUMA_INGEST_CLAIM",
                        "FORKRUN_NUMA_INGEST_REPORT",
                        "FORKRUN_NUMA_BLIND"):
                env.pop(key, None)
        opts = f"--nodes={nodes} -k -j {workers}"
        if blind:
            opts += " --dpl-numa-blind"
        opts += " -s cat"
        cmd = f". ./frun.bash; frun {opts} < {shlex.quote(self.src)}"
        proc = subprocess.Popen(
            ["bash", "-c", cmd], cwd=str(REPO), env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            start_new_session=True)
        try:
            out, err = proc.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, 9)
            proc.communicate()
            self.fail(f"Bash DPL run timed out: {cmd}")
        rep = None
        if dpl and os.path.exists(report):
            try:
                rep = _read_report(report)
            except (OSError, ValueError):
                rep = None
        return proc.returncode, out, err, rep

    def _assert_complete_report(self, rep, executors, n_claims=_CLAIMS):
        self.assertIsNotNone(rep, "DPL ingest report missing")
        self.assertEqual(rep["executor_count"], executors)
        self.assertEqual(rep["num_nodes"], executors)
        self.assertEqual(rep["total_claims"], n_claims)
        self.assertEqual(rep["total_acquired"], len(self.data))
        self.assertEqual(rep["total_materialized"], len(self.data))
        self.assertEqual(rep["total_write_failures"], 0)
        self.assertEqual(rep["cancelled"], 0)
        self.assertEqual(rep["failed"], 0)
        self.assertIs(rep["one_shared_memfd"], True)
        self.assertEqual(len(rep["nodes"]), executors)
        self.assertEqual(sorted(n["node"] for n in rep["nodes"]),
                         list(range(executors)))
        for nd in rep["nodes"]:
            self.assertEqual(nd["started"], 1)
            self.assertEqual(nd["write_failures"], 0)
        self.assertEqual(
            sum(n["claims_acquired"] for n in rep["nodes"]), n_claims)
        self.assertEqual(
            sum(n["bytes_materialized"] for n in rep["nodes"]),
            len(self.data))

    def test_bash_8_over_4_exact(self):
        rc, out, err, rep = self._run_frun(self.map_str, dpl=True)
        self.assertEqual(rc, 0, "stderr tail: "
                         + err[-2000:].decode("utf-8", "replace"))
        self.assertEqual(out, self.data)
        self._assert_complete_report(rep, 8)
        self.assertEqual(rep["placement_mode"], "numa-aware")

    def test_bash_8_over_4_numa_blind_exact(self):
        rc, out, err, rep = self._run_frun(self.map_str, dpl=True,
                                           blind=True)
        self.assertEqual(rc, 0, "stderr tail: "
                         + err[-2000:].decode("utf-8", "replace"))
        self.assertEqual(out, self.data)
        self._assert_complete_report(rep, 8)
        self.assertEqual(rep["placement_mode"], "numa-blind")
        self.assertEqual(rep["set_mempolicy_attempts_total"], 0)
        self.assertEqual(rep["set_mempolicy_success_total"], 0)
        for nd in rep["nodes"]:
            self.assertEqual(nd["set_mempolicy_calls"], 0)
            self.assertEqual(nd["affinity_ok"], 0)
            self.assertEqual(nd["mempolicy_ok"], 0)

    def test_bash_4_over_4_baseline_exact(self):
        rc, out, err, rep = self._run_frun(_overcommit_mapping(4, 4),
                                           dpl=True)
        self.assertEqual(rc, 0, "stderr tail: "
                         + err[-2000:].decode("utf-8", "replace"))
        self.assertEqual(out, self.data)
        self._assert_complete_report(rep, 4)

    def test_bash_legacy_8_over_4_control(self):
        rc, out, err, _ = self._run_frun(self.map_str, dpl=False)
        self.assertEqual(rc, 0, "stderr tail: "
                         + err[-2000:].decode("utf-8", "replace"))
        self.assertEqual(out, self.data)


if __name__ == "__main__":
    unittest.main()
