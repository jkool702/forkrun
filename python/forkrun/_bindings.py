"""ctypes bindings for the Python-facing substrate shim (W-PY1).

The shared object is built by ``make -f Makefile.substrate python-substrate``
from ``python/forkrun/_shim.c`` (which textually includes the engine TU, so
all fr_py_* entry points below are real exports; the engine's own
ring_*_main helpers stay static and are NOT bound here).

Guardrails: fork before threads (load in the parent before forking workers
is fine — the .so carries no thread state; payload native imports happen
post-fork in the worker). No pickle, no bash, no argv vectors anywhere.

GIL note (W-PY16 addendum): ctypes.CDLL releases the GIL during calls
(unlike PyDLL), so a blocking fr_py_* call never starves other Python
threads — but the design avoids the question anyway (scanner and reaper
run as separate processes, never as threads around a blocking call).
"""

from __future__ import annotations

import ctypes
import os

_LIB = None
_LIB_PATH = None

# fr_py_claim return codes (mirror do_lockfree_claim via the shim).
RC_OK = 0
RC_FAIL = 1
RC_EOF = 2


class FrPyBatch(ctypes.Structure):
    """Claim out-param (mirrors fr_py_batch_t in _shim.c).

    Identity fields match fr_state_t widths; offset/length/lines carry the
    payload byte window that fr_state_t deliberately excludes.
    """

    _fields_ = [
        ("batch_idx", ctypes.c_uint64),
        ("slots", ctypes.c_uint32),
        ("lines", ctypes.c_uint32),
        ("num_kills", ctypes.c_uint32),
        ("poisoned", ctypes.c_uint32),
        ("offset", ctypes.c_uint64),
        ("length", ctypes.c_uint64),
        ("major", ctypes.c_uint64),
        ("minor", ctypes.c_uint32),
    ]


class RecordDescriptor(ctypes.Structure):
    """W-PY21-B: output descriptor (mirrors fr_py_record_desc).

    C parses the [batch_idx u64][len u64][bytes] framing and fills
    these; Python slices result objects from the known boundaries.
    """

    _fields_ = [
        ("batch_idx", ctypes.c_uint64),
        ("offset", ctypes.c_uint64),
        ("length", ctypes.c_uint64),
    ]


class FrPyInterval(ctypes.Structure):
    """W-PY22: resume interval (mirrors FrPyInterval in _shim.c,
    layout-identical to the engine's IntervalNode {s, e}).
    """

    _fields_ = [
        ("start", ctypes.c_uint64),
        ("end", ctypes.c_uint64),
    ]


def _setup_signatures(lib) -> None:
    lib.fr_py_version.argtypes = []
    lib.fr_py_version.restype = ctypes.c_char_p
    lib.fr_py_init.argtypes = [ctypes.c_int, ctypes.c_int]
    lib.fr_py_init.restype = ctypes.c_int
    lib.fr_py_destroy.argtypes = []
    lib.fr_py_destroy.restype = ctypes.c_int
    lib.fr_py_ingest_done.argtypes = []
    lib.fr_py_ingest_done.restype = ctypes.c_int
    # "more bytes landed in ingress" signal, so the pre-flight can block
    # on the eventfd instead of spin-sleeping. Advisory only.
    lib.fr_py_ingest_data_post.argtypes = []
    lib.fr_py_ingest_data_post.restype = ctypes.c_int
    lib.fr_py_scan.argtypes = [ctypes.c_int]
    lib.fr_py_scan.restype = ctypes.c_int
    lib.fr_py_worker_init.argtypes = [ctypes.c_int, ctypes.c_int,
                                      ctypes.c_int, ctypes.c_int,
                                      ctypes.c_int]
    lib.fr_py_worker_init.restype = ctypes.c_int
    # Parent-side active_workers balance (WO-NUMA-STREAM-POISON-HANG);
    # optional-prototype block below covers pre-fix substrates.
    try:
        lib.fr_py_worker_dec.argtypes = [ctypes.c_int]
        lib.fr_py_worker_dec.restype = ctypes.c_int
    except AttributeError:
        pass
    lib.fr_py_claim.argtypes = [ctypes.POINTER(FrPyBatch)]
    lib.fr_py_claim.restype = ctypes.c_int
    lib.fr_py_ack.argtypes = [ctypes.c_int, ctypes.c_int]
    lib.fr_py_ack.restype = ctypes.c_int
    lib.fr_py_escrow_deposit.argtypes = [ctypes.c_uint]
    lib.fr_py_escrow_deposit.restype = ctypes.c_int
    lib.fr_py_abort.argtypes = []
    lib.fr_py_abort.restype = ctypes.c_int
    # WO-SIGINT-PROCESS-WIDE: process-wide deferral of SIGINT. begin()
    # swaps the kernel disposition (saving the host's), end() restores
    # it and reports whether a signal was recorded, cancel() is the
    # forked-child reset. See _signals.py for the one state machine.
    lib.fr_py_sigint_defer_begin.argtypes = []
    lib.fr_py_sigint_defer_begin.restype = ctypes.c_int
    lib.fr_py_sigint_defer_end.argtypes = []
    lib.fr_py_sigint_defer_end.restype = ctypes.c_int
    lib.fr_py_sigint_defer_cancel.argtypes = []
    lib.fr_py_sigint_defer_cancel.restype = ctypes.c_int
    lib.fr_py_poisoned_count.argtypes = []
    lib.fr_py_poisoned_count.restype = ctypes.c_uint
    # Poison-index relay (cleanroom stats channel). Not called from Python
    # -- the WORKER calls it, via $FRK_POISON_FD -- but every exported
    # fr_py_* symbol must be bound, and test_shim_abi enforces that.
    lib.fr_py_poison_relay.argtypes = [ctypes.c_uint32]
    lib.fr_py_poison_relay.restype = None
    # W-PY13 v1 fast paths (optional: absent on pre-v1 substrates — the
    # worker falls back to v0 subprocess/ctypes dispatch). Guarded per
    # symbol so a partial substrate never breaks signature setup.
    try:
        lib.fr_py_exec_spawn.argtypes = [
            ctypes.POINTER(ctypes.c_char_p), ctypes.c_int,
            ctypes.c_uint64, ctypes.c_uint64,
            ctypes.c_int, ctypes.c_int, ctypes.c_uint64]
        lib.fr_py_exec_spawn.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        lib.fr_py_plugin_call.argtypes = [
            ctypes.c_char_p, ctypes.c_char_p,
            ctypes.c_int, ctypes.c_int,
            ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64,
            ctypes.c_uint32, ctypes.c_uint32, ctypes.c_int, ctypes.c_int]
        lib.fr_py_plugin_call.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY14: C-level output emit (header + data via writev, signal).
        lib.fr_py_emit.argtypes = [
            ctypes.c_int, ctypes.c_int,
            ctypes.c_uint64, ctypes.c_uint64,
            ctypes.c_char_p, ctypes.c_uint64]
        lib.fr_py_emit.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY16: fallow reaper (IndexPacket pipe → punch-hole memfd).
        lib.fr_py_fallow_loop.argtypes = [ctypes.c_int, ctypes.c_int]
        lib.fr_py_fallow_loop.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY18: C splice worker loop (claim→sendfile→signal→ack).
        lib.fr_py_worker_splice_loop.argtypes = [
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int]
        lib.fr_py_worker_splice_loop.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY26: C plugin worker loop (claim→plugin→signal→ack).
        # on_error: 0 retry / 1 skip / 2 fail-fast.
        lib.fr_py_worker_plugin_loop.argtypes = [
            ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, ctypes.c_int]
        lib.fr_py_worker_plugin_loop.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-EXP-2 step C: the same plugin loop with an explicit logical
        # node id (last argument). The exec-based cleanroom launcher
        # resolves this by name; Python keeps the binding so the ABI
        # surface stays fully covered by the drift check.
        lib.fr_py_worker_plugin_loop_numa.argtypes = [
            ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int]
        lib.fr_py_worker_plugin_loop_numa.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-EXP-2 step C follow-up: PER-NODE completion evidence.
        # The global ingest-EOF marker is not a per-node completion
        # signal -- it says the source was consumed, not that this
        # node's indexer consumed its chunks or that this node's
        # scanner finished its ring state. Read-only: 1 complete,
        # 0 not complete, -1 no verdict.
        lib.fr_py_node_index_complete.argtypes = [ctypes.c_int]
        lib.fr_py_node_index_complete.restype = ctypes.c_int
        lib.fr_py_node_scan_complete.argtypes = [ctypes.c_int]
        lib.fr_py_node_scan_complete.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # Bind the logical node the next fr_py_worker_init call uses.
        # Used by the multi-node launcher to select a ring without a
        # second copy of the worker loop body.
        lib.fr_py_worker_bind_node.argtypes = [ctypes.c_int]
        lib.fr_py_worker_bind_node.restype = None
    except AttributeError:
        pass
    try:
        # W-PY33: C spawn worker loop (claim→spawn→signal→ack).
        # argv: NULL-terminated arg vector; argc is a redundancy
        # check (argv[argc] must be NULL). Rest mirrors the plugin
        # loop (order/trap/wincarn/retry_limit/on_error).
        lib.fr_py_worker_spawn_loop.argtypes = [
            ctypes.c_int, ctypes.POINTER(ctypes.c_char_p),
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int]
        lib.fr_py_worker_spawn_loop.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY18 addendum: kernel copy src[src_off,+len)→dst[dst_off)
        # (copy_file_range, then sendfile; -1 = use userspace loop).
        lib.fr_py_copy_range.argtypes = [
            ctypes.c_int, ctypes.c_uint64, ctypes.c_int,
            ctypes.c_uint64, ctypes.c_uint64]
        lib.fr_py_copy_range.restype = ctypes.c_int64
    except AttributeError:
        pass
    try:
        # W-PY18 addendum: borrowed MAP_SHARED window pointer.
        lib.fr_py_get_raw_window.argtypes = [
            ctypes.c_int, ctypes.c_uint64, ctypes.c_uint64]
        lib.fr_py_get_raw_window.restype = ctypes.c_void_p
    except AttributeError:
        pass
    try:
        # W-PY16: published-DATA-batch count (worker fork timing).
        lib.fr_py_data_ready.argtypes = []
        lib.fr_py_data_ready.restype = ctypes.c_uint64
    except AttributeError:
        pass
    try:
        # W-PY19: worker-local order-pipe fd for ordered acks.
        lib.fr_py_set_order_pipe.argtypes = [ctypes.c_int]
        lib.fr_py_set_order_pipe.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY19: spawn-aware scan (scanner → reactor spawn pipe).
        lib.fr_py_scan_with_spawn.argtypes = [ctypes.c_int, ctypes.c_int]
        lib.fr_py_scan_with_spawn.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY19: C-level orderer (ring_order_main in a forked child).
        lib.fr_py_orderer.argtypes = [ctypes.c_int, ctypes.c_int,
                                      ctypes.c_int, ctypes.c_int]
        lib.fr_py_orderer.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21: NUMA-aware init (--numa-map topology).
        lib.fr_py_init_numa.argtypes = [ctypes.c_int, ctypes.c_int,
                                        ctypes.c_int, ctypes.c_char_p]
        lib.fr_py_init_numa.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21: NUMA pipeline stages (ingest/indexer/scanner/fallow).
        lib.fr_py_numa_ingest.argtypes = [ctypes.c_int, ctypes.c_int,
                                          ctypes.c_int]
        lib.fr_py_numa_ingest.restype = ctypes.c_int
        # G4 DPL surface (optional; callers feature-check).
        try:
            lib.fr_py_dpl_ingest.argtypes = [ctypes.c_int, ctypes.c_int,
                                             ctypes.c_int, ctypes.c_char_p,
                                             ctypes.c_char_p, ctypes.c_int,
                                             ctypes.c_char_p, ctypes.c_int,
                                             ctypes.c_int]
            lib.fr_py_dpl_ingest.restype = ctypes.c_int
            # Track 3: blind-mode arm/disarm for the next init epoch.
            # Optional symbol; init_engine feature-checks it (a stale
            # substrate without it cannot honour blind and must fail
            # loudly there, never silently run aware).
            try:
                lib.fr_py_set_dpl_blind.argtypes = [ctypes.c_int]
                lib.fr_py_set_dpl_blind.restype = ctypes.c_int
            except AttributeError:
                pass
            lib.fr_py_dpl_launch.argtypes = [ctypes.POINTER(ctypes.c_uint64)]
            lib.fr_py_dpl_launch.restype = ctypes.c_int
            try:
                lib.fr_py_dpl_launch_ext.argtypes = [ctypes.POINTER(ctypes.c_uint64)]
                lib.fr_py_dpl_launch_ext.restype = ctypes.c_int
            except AttributeError:
                pass   # older substrate: launch_ext unavailable
            lib.fr_py_dpl_source_identity.argtypes = [
                ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_uint64)]
            lib.fr_py_dpl_source_identity.restype = ctypes.c_int
            lib.fr_py_dpl_frontier.argtypes = [ctypes.POINTER(ctypes.c_uint64)]
            lib.fr_py_dpl_frontier.restype = ctypes.c_int
        except AttributeError:
            pass
    except AttributeError:
        pass
    try:
        lib.fr_py_indexer_numa.argtypes = [ctypes.c_int, ctypes.c_int]
        lib.fr_py_indexer_numa.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        lib.fr_py_numa_scanner.argtypes = [ctypes.c_int, ctypes.c_int,
                                           ctypes.c_int, ctypes.c_int]
        lib.fr_py_numa_scanner.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        lib.fr_py_fallow_phys.argtypes = [ctypes.c_int, ctypes.c_int]
        lib.fr_py_fallow_phys.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21: per-node published-DATA-batch count.
        lib.fr_py_data_ready_node.argtypes = [ctypes.c_int]
        lib.fr_py_data_ready_node.restype = ctypes.c_uint64
    except AttributeError:
        pass
    try:
        # W-PYZEROCOPY: read-only mapping of a result stream, so the
        # collect can hand back memoryview slices instead of copying
        # every record. Paired: the caller wraps the address in a ctypes
        # array with a weakref.finalize that calls fr_py_unmap, so the
        # mapping outlives every slice taken from it.
        lib.fr_py_map_readonly.argtypes = [ctypes.c_int,
                                          ctypes.c_uint64,
                                          ctypes.POINTER(ctypes.c_uint64)]
        lib.fr_py_map_readonly.restype = ctypes.c_int
        lib.fr_py_unmap.argtypes = [ctypes.c_uint64, ctypes.c_uint64]
        lib.fr_py_unmap.restype = None
    except AttributeError:
        pass
    try:
        # W-PYFORKGATE: non-destructive per-node backlog level, for the
        # NUMA fork gate's "enough published work to feed this node's
        # workers" test. Distinct from fr_py_data_ready_node above, which
        # is consume-once.
        lib.fr_py_backlog_node.argtypes = [ctypes.c_int]
        lib.fr_py_backlog_node.restype = ctypes.c_uint64
    except AttributeError:
        pass
    try:
        # W-PY21: NUMA ingest-EOF-posted query (helper classification).
        lib.fr_py_ingest_eof_posted.argtypes = []
        lib.fr_py_ingest_eof_posted.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # F-NUMA1: read-only per-node completion snapshot
        # (write_idx, read_idx, scanner_finished, chunk_head,
        # chunk_tail, tail_empty). Absent on pre-diagnostic builds —
        # callers treat that as "telemetry unavailable", never fatal.
        lib.fr_py_diag_node.argtypes = [ctypes.c_int,
                                        ctypes.POINTER(ctypes.c_uint64)]
        lib.fr_py_diag_node.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY31: read-only waiter accounting.  fr_py_active_waiters
        # returns the engine gauge the scanner consults;
        # fr_py_worker_probe reports (txn state, txn node, shim waiter
        # registration word) for one wid.  Tests and supervision
        # diagnostics only — no run-path caller.
        lib.fr_py_active_waiters.argtypes = [ctypes.c_int]
        lib.fr_py_active_waiters.restype = ctypes.c_int
        lib.fr_py_worker_probe.argtypes = [
            ctypes.c_int, ctypes.POINTER(ctypes.c_uint32)]
        lib.fr_py_worker_probe.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # C0.7: committed DATA frames for one node, read after producers
        # are quiescent. Separate from fr_py_diag_node (whose callers
        # allocate exactly six values, so widening it would overrun
        # them) and deliberately NOT the generic complete-frame count,
        # which includes non-DATA dispositions the parent filters.
        # Absent on older substrates -- callers treat a missing symbol as
        # "certificate unavailable", never as a pass.
        lib.fr_py_committed_data_frames.argtypes = [ctypes.c_int,
                                                    ctypes.POINTER(
                                                        ctypes.c_uint64)]
        lib.fr_py_committed_data_frames.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21-A: C drain process (data/control path separation).
        lib.fr_py_drain_loop.argtypes = [ctypes.c_int,
                                         ctypes.POINTER(ctypes.c_int),
                                         ctypes.c_int, ctypes.c_int,
                                         ctypes.c_int]
        lib.fr_py_drain_loop.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21-B: direct ack (no argv/snprintf/atoi round-trip).
        lib.fr_py_ack_direct.argtypes = [ctypes.c_int, ctypes.c_int]
        lib.fr_py_ack_direct.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21-B: batch commit (fr_py_emit + fr_py_ack_direct).
        # Returns 0 ok, -1 output failure, -2 signal failure,
        # -3 ack failure. data=None passes NULL (no output).
        lib.fr_py_complete.argtypes = [
            ctypes.c_int, ctypes.c_uint64, ctypes.c_uint64,
            ctypes.c_int, ctypes.c_int,
            ctypes.c_char_p, ctypes.c_uint64]
        lib.fr_py_complete.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21-B: C sequential spill (pipes/sockets fallback).
        lib.fr_py_spill_sequential.argtypes = [
            ctypes.c_int, ctypes.c_int, ctypes.c_uint64]
        lib.fr_py_spill_sequential.restype = ctypes.c_int64
    except AttributeError:
        pass
    try:
        # P1-3: UDF helper entry points, bound by the launcher pre-fork.
        # The C types mirror fr_udf.h exactly; see test_shim_abi, which
        # checks arity against the generated signature table.
        lib.fr_py_udf_bind.argtypes = [
            ctypes.c_void_p, ctypes.c_void_p]
        lib.fr_py_udf_bind.restype = ctypes.c_int
        lib.fr_py_worker_udf_loop.argtypes = [
            ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p,
            ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int]
        lib.fr_py_worker_udf_loop.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # P5: terminal control dispositions (SKIPPED / POISONED).
        lib.fr_py_emit_disposition.argtypes = [
            ctypes.c_int, ctypes.c_int, ctypes.c_uint64,
            ctypes.c_uint64, ctypes.c_uint32]
        lib.fr_py_emit_disposition.restype = ctypes.c_int
        # STAGE0: publication is a separate step from emit, and carries
        # the committed frontier rather than a batch index.
        lib.fr_py_notify_committed.argtypes = [ctypes.c_int, ctypes.c_int,
                                               ctypes.c_uint64]
        lib.fr_py_notify_committed.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY21-B: C descriptor parsing (map() collect path).
        lib.fr_py_parse_descriptors.argtypes = [
            ctypes.c_char_p, ctypes.c_uint64,
            ctypes.POINTER(RecordDescriptor), ctypes.c_uint64]
        lib.fr_py_parse_descriptors.restype = ctypes.c_int64
    except AttributeError:
        pass
    try:
        # W-PY22: structured resume snapshot (out-params, no stdout).
        lib.fr_py_resume_snapshot.argtypes = [
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(FrPyInterval),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_uint32]
        lib.fr_py_resume_snapshot.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY22: set resume state (typed params, no argv).
        lib.fr_py_set_resume_state.argtypes = [
            ctypes.c_uint64, ctypes.c_uint64,
            ctypes.POINTER(FrPyInterval), ctypes.c_uint32]
        lib.fr_py_set_resume_state.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY22: resume-mode query.
        lib.fr_py_is_resume_mode.argtypes = []
        lib.fr_py_is_resume_mode.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY28: worker-local output fd for txn publication.
        lib.fr_py_set_output_fd.argtypes = [ctypes.c_int]
        lib.fr_py_set_output_fd.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY28: ack-offset sync for (re)spawned workers.
        lib.fr_py_ack_init.argtypes = [ctypes.c_int]
        lib.fr_py_ack_init.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY28: parent-side universal recovery (0..5 decision).
        lib.fr_py_recover_worker.argtypes = [ctypes.c_int, ctypes.c_int,
                                             ctypes.c_int, ctypes.c_int]
        lib.fr_py_recover_worker.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # W-PY29: manual output-cursor advance (v0 direct-write path).
        lib.fr_py_output_advanced.argtypes = [ctypes.c_uint64]
        lib.fr_py_output_advanced.restype = ctypes.c_int
    except AttributeError:
        pass
    try:
        # D-PORT2: read-only abort-reason query (0 unset, 1 SIGPIPE/
        # downstream close, 2 internal fault; -1 no engine). Missing
        # on pre-D-PORT2 substrates — callers fall back to treating
        # every non-zero helper death as fatal.
        lib.fr_py_abort_reason.argtypes = []
        lib.fr_py_abort_reason.restype = ctypes.c_int
    except AttributeError:
        pass


def load(path: str | None = None):
    """Load the substrate .so and set up signatures. Idempotent per path."""
    global _LIB, _LIB_PATH
    if path is None:
        path = find_substrate()
    if _LIB is not None and _LIB_PATH == path:
        return _LIB
    lib = ctypes.CDLL(path)
    _setup_signatures(lib)
    _LIB = lib
    _LIB_PATH = path
    return lib


def get() -> ctypes.CDLL:
    """Return the loaded library, loading the default search path first."""
    if _LIB is None:
        load()
    assert _LIB is not None
    return _LIB


def _substrate_candidates():
    """Co-located candidate paths (no CWD — W-REL5-C1, D10-class).

    A CWD-planted libforkrun_python.so must never load: the substrate
    is dlopened before any validation runs, so CWD entries are a
    library-load hijack primitive. Explicit opt-in remains via
    $FORKRUN_LIB (checked by find_substrate before these).
    """
    pkg_dir = os.path.dirname(os.path.abspath(__file__))
    return [
        os.path.join(pkg_dir, "libforkrun_python.so"),
        os.path.join(os.path.dirname(pkg_dir), "libforkrun_python.so"),
        os.path.join(os.path.dirname(os.path.dirname(pkg_dir)),
                     "libforkrun_python.so"),
    ]


def find_substrate() -> str:
    """Locate libforkrun_python.so.

    Search order: $FORKRUN_LIB, the package directory (co-located build),
    the repo root. CWD is deliberately NOT searched (C1).
    """
    env = os.environ.get("FORKRUN_LIB")
    if env:
        if not os.path.exists(env):
            raise FileNotFoundError(
                "FORKRUN_LIB=%r does not exist" % (env,))
        return env
    for cand in _substrate_candidates():
        if os.path.exists(cand):
            return cand
    raise FileNotFoundError(
        "libforkrun_python.so not found — run "
        "'make -f Makefile.substrate python-substrate'")

__all__ = ["FrPyBatch", "RecordDescriptor", "FrPyInterval",
           "RC_OK", "RC_FAIL", "RC_EOF",
           "load", "get", "find_substrate", "v1_available"]


def v1_available(lib=None) -> dict:
    """W-PY13: which C-level fast paths the loaded substrate offers.

    Respects the FORKRUN_NO_V1 kill switch (test escape hatch + operator
    override: forces v0 even when the symbols exist).

    On the "udf" key specifically: True means **a candidate helper file
    is present**, NOT that the launcher has validated it. The two differ
    in the way that matters: a helper can be present and still be
    incompatible with the running interpreter (wrong CPython minor), in
    which case the launcher refuses it before initialising anything and
    the call degrades to the in-process path. `udf` is False in that case
    too, but False is not proof of either "no file" or "validated" — it
    means the cleanroom UDF accelerator is not available to this caller.
    """
    if lib is None:
        lib = get()
    if os.environ.get("FORKRUN_NO_V1"):
        # "udf" appears in EVERY return shape, including this one: a
        # consumer reading caps["udf"] must not KeyError here. This branch
        # is the documented two-shape contract (roadmap 5.3).
        return {"exec": False, "plugin": False, "emit": False,
                "splice": False, "ack_direct": False, "complete": False,
                "spill": False, "parse": False, "resume": False,
                "plugin_loop": False, "spawn_loop": False,
                "orderer": False, "order_pipe": False,
                "scan_spawn": False, "numa": False,
                "drain": False, "udf": False}
    has = hasattr
    # UDF is not a substrate symbol -- the helper is a separate per-minor
    # file (DECISION-01 6.2.1), so its availability is a filesystem
    # question. helper_path() already honours FORKRUN_NO_UDF, so reading
    # it here means the capability report and the routing decision cannot
    # disagree.
    try:
        from ._udf import helper_path as _udf_helper
        udf_cap = _udf_helper() is not None
    except Exception:
        # An unimportable _udf module must not take down a capability
        # report; the route degrades to in-process either way.
        udf_cap = False
    return {"udf": udf_cap,
            "exec": has(lib, "fr_py_exec_spawn"),
            "plugin": has(lib, "fr_py_plugin_call"),
            "emit": has(lib, "fr_py_emit"),
            "splice": has(lib, "fr_py_worker_splice_loop"),
            "orderer": hasattr(lib, "fr_py_orderer"),
            "order_pipe": hasattr(lib, "fr_py_set_order_pipe"),
            "scan_spawn": hasattr(lib, "fr_py_scan_with_spawn"),
            "numa": all(hasattr(lib, s) for s in (
                "fr_py_init_numa", "fr_py_numa_ingest",
                "fr_py_indexer_numa", "fr_py_numa_scanner",
                "fr_py_fallow_phys", "fr_py_data_ready_node",
                "fr_py_ingest_eof_posted")),
            "plugin_loop": has(lib, "fr_py_worker_plugin_loop"),
            "spawn_loop": has(lib, "fr_py_worker_spawn_loop"),
            "drain": hasattr(lib, "fr_py_drain_loop"),
            "ack_direct": has(lib, "fr_py_ack_direct"),
            "complete": has(lib, "fr_py_complete"),
            "spill": has(lib, "fr_py_spill_sequential"),
            "parse": has(lib, "fr_py_parse_descriptors"),
            "resume": all(has(lib, s) for s in (
                "fr_py_resume_snapshot", "fr_py_set_resume_state",
                "fr_py_is_resume_mode"))}
