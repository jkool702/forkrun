"""Architecture contract for Bash ingest-death detection (parity-1).

Guards the invariants the runtime fault tests (UNIT_TESTS LB1-LB4) cannot
see structurally:

* exactly one INGEST_DEATH classification arm in frun.bash (single source
  of truth — the poll builtin reports liveness only, the handler classifies);
* inside that arm, ordering is reap -> consult abort reason -> ring_abort
  (the D6 excuse-before-abort rule: a consult after the abort would read
  the reason the abort itself just published and excuse every death);
* ring_poll type 5 is loaded non-core (count_core=0) from optional argv[7];
* fork order: parent closes the ingest write end before indexer forks;
* DPL external-abort wake: evfd_ingest_eof co-polled in the input read,
  cv_input uses bounded timed slices, and no pthread_cancel anywhere.

Mutation intent: moving `ring_abort_reason` after `ring_abort` in the arm,
adding a second classification site, marking type 5 core, or reverting the
DPL timedwait must fail here even if a casual run happens to pass.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FRUN = (ROOT / "frun.bash").read_text()
RING = (ROOT / "forkrun_ring.c").read_text()
DPL = (ROOT / "distributed_pwrite_lazy.c").read_text()


def _arm(text, marker):
    start = text.index(marker)
    end = text.index("\n                EOF)", start)
    return text[start:end]


class TestIngestDeathContract(unittest.TestCase):
    def test_single_classification_arm(self):
        self.assertEqual(FRUN.count("INGEST_DEATH)"), 1)
        self.assertEqual(FRUN.count("Ingest died unexpectedly"), 1)

    def test_excuse_before_abort_ordering(self):
        arm = _arm(FRUN, "INGEST_DEATH)")
        i_wait = arm.index('wait "${INGEST_P}"')
        i_reason = arm.index("ring_abort_reason _ing_reason")
        m_abort = re.search(r"(?m)^\s*ring_abort\s*$", arm)
        self.assertIsNotNone(m_abort)
        i_abort = m_abort.start()
        self.assertLess(i_wait, i_reason)
        self.assertLess(i_reason, i_abort)

    def test_handler_drops_slot_and_unsets_pid(self):
        arm = _arm(FRUN, "INGEST_DEATH)")
        self.assertIn("unset 'fd_ingest_death_r' 'fd_ingest_death_w' 'INGEST_P'", arm)

    def test_type5_noncore_and_dispatch(self):
        self.assertIn("ring_poll_load_list(ingest_pairs, 5, 0,", RING)
        self.assertIn('ev = "INGEST_DEATH"', RING)
        self.assertIn("argv[7]", RING)

    def test_fork_order_and_pid_capture(self):
        i_pipe = FRUN.index("ring_pipe fd_ingest_death_r fd_ingest_death_w")
        i_launch = FRUN.index("( exec {fd_ingest_death_r}<&- {fd_trap_ack_w}>&-; ring_numa_ingest")
        i_pid = re.search(r"(?m)^\s*INGEST_P=\$!\s*$", FRUN).start()
        i_closew = FRUN.index("exec {fd_ingest_death_w}>&-")
        i_indexer_loop = FRUN.index("for (( i=0; i<FORKRUN_NUM_NODES; i++ )); do\n                    ring_pipe fd_indexer_death_r")
        self.assertLess(i_pipe, i_launch)
        self.assertLess(i_launch, i_pid)
        self.assertLess(i_pid, i_closew)
        self.assertLess(i_closew, i_indexer_loop)
        # UMA launch carries the same contract.
        self.assertIn("( exec {fd_ingest_death_r}<&- {fd_trap_ack_w}>&-; ring_copy", FRUN)

    def test_dpl_external_abort_wake_present(self):
        self.assertIn("pthread_cond_timedwait(&c->cv_input", DPL)
        # Block form: the slice-expired branch re-evaluates (R5-02
        # cutoff check) before continuing the wait loop.
        self.assertIn("if (_wrc == ETIMEDOUT) {", DPL)
        self.assertIn("/* slice expired: re-evaluate */", DPL)
        # Input poll co-watches the alarm eventfd.
        read_region = DPL[DPL.index("fr_dist_read_claim"):DPL.index("fr_dist_pwrite_full")]
        self.assertIn("evfd_ingest_eof", read_region)
        self.assertNotIn("pthread_cancel", DPL)


class TestFrontierAccessorContract(unittest.TestCase):
    """G1: publication commit ordering + read-only accessor guards."""

    def test_head_store_precedes_publish_idx_store(self):
        # Anchor on the DEFINITIONS: earlier comment mentions of these
        # names occur before the bodies (slicing from a mention yields
        # an empty/wrong region -- the stale-test failure this fixes).
        pub = DPL[DPL.index("static void fr_dist_publish_locked("):
                  DPL.index("static void fr_dist_publish_eof(")]
        self.assertLess(pub.index("__atomic_store_n(&t_state->chunk_queue_head"),
                        pub.index("__atomic_store_n(&g_state->ingest_publish_idx"))
        eof = DPL[DPL.index("static void fr_dist_publish_eof("):]
        self.assertLess(eof.index("__atomic_store_n(&t_state_eof->chunk_queue_head"),
                        eof.index("__atomic_store_n(&g_state->ingest_eof_idx"))

    def test_accessor_is_read_only(self):
        ring = (ROOT / "forkrun_ring.c").read_text()
        region = ring[ring.index("static int ring_dpl_frontier_main"):]
        self.assertNotIn("__atomic_store", region)
        self.assertNotIn("sys_write", region)
        self.assertIn("fr_dpl_frontier_reconcile(N, heads", region)
        self.assertIn("DPL_FRONTIER_V1", region)

    def test_single_helper_definition(self):
        self.assertEqual(DPL.count("static int fr_dpl_frontier_reconcile"), 1)


if __name__ == "__main__":
    unittest.main()
