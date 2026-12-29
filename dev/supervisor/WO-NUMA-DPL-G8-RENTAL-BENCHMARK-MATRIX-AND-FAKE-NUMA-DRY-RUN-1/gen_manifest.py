#!/usr/bin/env python3
"""Generate BENCHMARK_MANIFEST.json (canonical G8 cell list).

Deterministic: same inputs -> same manifest. The runner
(run_g8_benchmarks.py) generates every command from this manifest;
no handwritten command lists elsewhere (runbook references cell ids).
"""
import json
import os
import sys

import resource_guard as _rg

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "BENCHMARK_MANIFEST.json")

# large bumped 4GiB -> 10GiB after the first dry run (owner direction):
# at 256MiB-4GiB the measured rates were startup/dispatch-dominated
# (~300MB/s end-to-end), hiding steady-state ingest throughput.
# 10GiB inputs are pre-generated untimed (runner fixture step), live
# input+output <= ~20GiB < 25% of the 128GiB host.
SIZES = {"medium": 268435456, "large": 10737418240, "p2g": 2147483648}
Q_DEFAULT = 2097152
Q_SWEEP = [262144, 1048576, 4194304]


def cell(cid, mode, frontend, workload, size, workers, gnodes, selected,
         q=None, stage0_variant=None, prefault=None, mandatory=True,
         tags=(), integrity=None, payload_kind=None, plugin_fn=None,
         validation=None, placement="aware", reps=None, timeout_s=None,
         ml_system=None, zero_copy=False, pread_only=False, pin_only=False, input_placement="tmpfs",
         cache_mode=None, ml_variants=None):
    c = {
        "benchmark_id": cid,
        "mode": mode,
        "frontend": frontend,
        "workload": workload,
        "size_class": size,
        "input_bytes": SIZES[size] if size in SIZES else None,
        "workers": workers,
        "global_nodes": gnodes,
        "selected_nodes": selected,
        "q_bytes": q,
        "stage0_variant": stage0_variant,
        "prefault_mode": prefault,
        "integrity_mode": integrity,
        "warmup": 1 if mode == "stage0" else 2,
        "reps": reps if reps is not None else 5,
        "timeout_s": timeout_s if timeout_s is not None
        else (600 if workload == "W4" else 300),
        "validation": validation or "sha256-exact-vs-expected-transform",  # label historical: runner now hashes xxh3_128 (FULLDRY); renamed classes would break the byte-identical default-manifest gate
        "payload_kind": payload_kind,
        "plugin_fn": plugin_fn,
        "mandatory": mandatory,
        "placement": placement,
        "tags": sorted(set(tags)),
    }
    # ml_system/zero_copy/input_placement/cache_mode keys only when
    # non-default: the default manifest must stay byte-identical
    # (rental-prep regression gate).
    if ml_system is not None:
        c["ml_system"] = ml_system
    if zero_copy:
        c["zero_copy"] = True
    if pread_only:
        c["pread_only"] = True
    if pin_only:
        c["pin_only"] = True
    if input_placement != "tmpfs":
        c["input_placement"] = input_placement
    if cache_mode is not None:
        c["cache_mode"] = cache_mode
    if ml_variants is not None:
        c["ml_variants"] = ml_variants
    return c


def build():
    cells = {}

    def add(c, *tags):
        key = (c["mode"], c["frontend"], c["workload"], c["size_class"],
               c["workers"], c["global_nodes"], tuple(c["selected_nodes"]),
               c["q_bytes"], c["stage0_variant"], c["prefault_mode"],
               c.get("integrity_mode"), c.get("payload_kind"),
               c.get("plugin_fn"), c.get("placement", "aware"))
        if key in cells:
            cells[key]["tags"] = sorted(set(cells[key]["tags"]) | set(tags))
            return
        c["tags"] = sorted(set(c["tags"]) | set(tags))
        cells[key] = c

    # --- Core production matrix (Bash primary, workers=14 physical) ---
    core_workloads = [("W1", "medium"), ("W1", "large"),
                      ("W2", "medium"), ("W2", "large"),
                      ("W3", "medium"), ("W4", "medium")]
    for w, sz in core_workloads:
        add(cell(f"prod-bash-{w.lower()}-{sz}-uma-w14", "uma", "bash", w, sz,
                 14, 1, [0], tags=("core",)))
        for n in (2, 4):
            add(cell(f"prod-bash-{w.lower()}-{sz}-legacy-n{n}-w14", "legacy",
                     "bash", w, sz, 14, n, list(range(n)), tags=("core",)))
            add(cell(f"prod-bash-{w.lower()}-{sz}-dpl-n{n}-w14-q2M", "dpl",
                     "bash", w, sz, 14, n, list(range(n)), q=Q_DEFAULT,
                     tags=("core",)))

    # --- Python locked subset ---
    for w, sz in [("W1", "medium"), ("W1", "large"), ("W2", "medium"),
                  ("W2", "large"), ("W4", "medium")]:
        add(cell(f"prod-pylocked-{w.lower()}-{sz}-uma-w14", "uma",
                 "python-locked", w, sz, 14, 1, [0], tags=("core",)))
        for n in (2, 4):
            add(cell(f"prod-pylocked-{w.lower()}-{sz}-legacy-n{n}-w14",
                     "legacy", "python-locked", w, sz, 14, n, list(range(n)),
                     tags=("core",)))
            add(cell(f"prod-pylocked-{w.lower()}-{sz}-dpl-n{n}-w14-q2M",
                     "dpl", "python-locked", w, sz, 14, n, list(range(n)),
                     q=Q_DEFAULT, tags=("core",)))
    # Python streaming subset
    for mode in ("legacy", "dpl"):
        add(cell(f"prod-pystream-w2-medium-{mode}-n4-w14", mode,
                 "python-stream", "W2", "medium", 14, 4, [0, 1, 2, 3],
                 q=Q_DEFAULT if mode == "dpl" else None,
                 tags=("core", "streaming")))

    # --- Worker scaling (Bash, large W1 + W4) ---
    for w, sz in (("W1", "large"), ("W4", "medium")):
        for workers in (1, 4, 28):  # 14 = core cells (deduped)
            add(cell(f"scale-bash-{w.lower()}-{sz}-uma-w{workers}", "uma",
                     "bash", w, sz, workers, 1, [0], tags=("worker-scaling",)))
            add(cell(f"scale-bash-{w.lower()}-{sz}-legacy-n4-w{workers}",
                     "legacy", "bash", w, sz, workers, 4, [0, 1, 2, 3],
                     tags=("worker-scaling",)))
            add(cell(f"scale-bash-{w.lower()}-{sz}-dpl-n4-w{workers}-q2M",
                     "dpl", "bash", w, sz, workers, 4, [0, 1, 2, 3],
                     q=Q_DEFAULT, tags=("worker-scaling",)))

    # --- DPL Q sensitivity (Bash) ---
    for w, sz in (("W1", "large"), ("W4", "medium")):
        for q in Q_SWEEP:
            for n in (2, 4):
                add(cell(f"qsweep-bash-{w.lower()}-{sz}-dpl-n{n}-w14-q{q//1024}K",
                         "dpl", "bash", w, sz, 14, n, list(range(n)), q=q,
                         tags=("q-sweep",)))

    # --- Noncontiguous DPL subset (production correctness) ---
    add(cell("prod-bash-w2-medium-dpl-noncontig13-w14-q2M", "dpl", "bash",
             "W2", "medium", 14, 4, [1, 3], q=Q_DEFAULT,
             tags=("core", "noncontiguous")))
    add(cell("prod-pylocked-w2-medium-dpl-noncontig13-w14-q2M", "dpl",
             "python-locked", "W2", "medium", 14, 4, [1, 3], q=Q_DEFAULT,
             tags=("core", "noncontiguous")))

    # --- Stage0 (source acdfa285, extracted tree; see DESIGN) ---
    # Integrity split (measured G8): full mode = consumer runs two
    # scalar FNV-1a passes/byte on one thread (~450MB/s ceiling — that
    # is what the first dry run measured). Headline throughput therefore
    # uses diagnostic (ordering+accounting still enforced, no FNV
    # passes — the historical multi-GB/s regime), with full-integrity
    # spot cells per binary family for byte-content correctness.
    for variant, pref in (("uma_direct", "none"), ("lazy", "lazy"),
                          ("serial_madvise", "serial"),
                          ("pipeline_madvise", "pipeline")):
        add(cell(f"stage0-base-{variant}-n2", "stage0", "stage0", "W1",
                 "large", 1, 2, [0, 1], stage0_variant=variant,
                 prefault=pref, tags=("stage0",), integrity="diagnostic"))
    for dest in ("pwrite", "mmap"):
        for prep, pref in (("lazy", "lazy"), ("serial_madvise", "serial"),
                           ("pipeline_madvise", "pipeline")):
            for n in (2, 4):
                add(cell(f"stage0-dist-{dest}-{prep}-n{n}-q1M", "stage0",
                         "stage0", "W1", "large", 1, n, list(range(n)),
                         q=1048576, stage0_variant=f"{dest}_{prep}",
                         prefault=pref, tags=("stage0", "distributed-mmap"
                                              if dest == "mmap" else "stage0-dist"),
                         integrity="diagnostic"))
    # distributed Q sensitivity subset (mmap/pwrite lazy, N4)
    for dest in ("mmap", "pwrite"):
        for q in (262144, 4194304):
            add(cell(f"stage0-dist-{dest}-lazy-n4-q{q//1024}K", "stage0",
                     "stage0", "W1", "large", 1, 4, [0, 1, 2, 3], q=q,
                     stage0_variant=f"{dest}_lazy", prefault="lazy",
                     mandatory=False, tags=("stage0", "q-sweep"),
                     integrity="diagnostic"))
    # full-integrity correctness spot cells (one per binary family)
    add(cell("stage0-base-lazy-n2-fullinteg", "stage0", "stage0", "W1",
             "large", 1, 2, [0, 1], stage0_variant="lazy", prefault="lazy",
             tags=("stage0", "correctness"), integrity="full"))
    for dest in ("mmap", "pwrite"):
        add(cell(f"stage0-dist-{dest}-lazy-n4-q1M-fullinteg", "stage0",
                 "stage0", "W1", "large", 1, 4, [0, 1, 2, 3], q=1048576,
                 stage0_variant=f"{dest}_lazy", prefault="lazy",
                 tags=("stage0", "correctness"), integrity="full"))

    # --- C-plugin tier (added after dry run 1: echo/Python payloads were
    # dispatch-bound ~0.3-1GB/s; the established ML C plugins process
    # batches in-process at 1.4-1.6GB/s class rates). Self-consistent
    # validation: rc0 + identical output sha across modes at report time.
    _SC = "self-consistent:rc0+cross-mode-sha-equality"
    for variant, wname in (("light", "ML-LIGHT"), ("medium", "ML-MEDIUM")):
        fn = f"ml_process_{variant}"
        add(cell(f"plugin-bash-{wname.lower()}-p2g-uma-w14", "uma", "bash",
                 wname, "p2g", 14, 1, [0], payload_kind="plugin",
                 plugin_fn=fn, validation=_SC, tags=("plugin",)))
        add(cell(f"plugin-bash-{wname.lower()}-p2g-legacy-n4-w14", "legacy",
                 "bash", wname, "p2g", 14, 4, [0, 1, 2, 3],
                 payload_kind="plugin", plugin_fn=fn, validation=_SC,
                 tags=("plugin",)))
        add(cell(f"plugin-bash-{wname.lower()}-p2g-dpl-n4-w14-q2M", "dpl",
                 "bash", wname, "p2g", 14, 4, [0, 1, 2, 3], q=Q_DEFAULT,
                 payload_kind="plugin", plugin_fn=fn, validation=_SC,
                 tags=("plugin",)))
        add(cell(f"plugin-pylocked-{wname.lower()}-p2g-uma-w14", "uma",
                 "python-locked", wname, "p2g", 14, 1, [0],
                 payload_kind="plugin", plugin_fn=fn, validation=_SC,
                 tags=("plugin",)))
        add(cell(f"plugin-pylocked-{wname.lower()}-p2g-legacy-n4-w14",
                 "legacy", "python-locked", wname, "p2g", 14, 4, [0, 1, 2, 3],
                 payload_kind="plugin", plugin_fn=fn, validation=_SC,
                 tags=("plugin",)))
        add(cell(f"plugin-pylocked-{wname.lower()}-p2g-dpl-n4-w14-q2M",
                 "dpl", "python-locked", wname, "p2g", 14, 4, [0, 1, 2, 3],
                 q=Q_DEFAULT, payload_kind="plugin", plugin_fn=fn,
                 validation=_SC, tags=("plugin",)))
    # yyjson medium (Python plugin path; Bash -C same .so)
    for fe, pfx in (("bash", "plugin-bash"), ("python-locked", "plugin-pylocked")):
        add(cell(f"{pfx}-ml-medium-yyjson-p2g-uma-w14", "uma", fe,
                 "ML-MEDIUM", "p2g", 14, 1, [0], payload_kind="plugin",
                 plugin_fn="ml_process_medium_yyjson", validation=_SC,
                 tags=("plugin", "yyjson")))
        add(cell(f"{pfx}-ml-medium-yyjson-p2g-dpl-n4-w14-q2M", "dpl", fe,
                 "ML-MEDIUM", "p2g", 14, 4, [0, 1, 2, 3], q=Q_DEFAULT,
                 payload_kind="plugin", plugin_fn="ml_process_medium_yyjson",
                 validation=_SC, tags=("plugin", "yyjson")))
    # heavy C plugin (Bash + Python, UMA + DPL@4)
    for fe, pfx in (("bash", "plugin-bash"), ("python-locked", "plugin-pylocked")):
        add(cell(f"{pfx}-ml-heavy-p2g-uma-w14", "uma", fe, "ML-HEAVY", "p2g",
                 14, 1, [0], payload_kind="plugin",
                 plugin_fn="ml_process_heavy", validation=_SC,
                 tags=("plugin",)))
        add(cell(f"{pfx}-ml-heavy-p2g-dpl-n4-w14-q2M", "dpl", fe, "ML-HEAVY",
                 "p2g", 14, 4, [0, 1, 2, 3], q=Q_DEFAULT,
                 payload_kind="plugin", plugin_fn="ml_process_heavy",
                 validation=_SC, tags=("plugin",)))
    # discard/builtin ceiling probes (no output records; ingest+dispatch
    # only): Bash `:` with -s, Python payload returning None.
    add(cell("discard-bash-w1-large-uma-w14", "uma", "bash", "W1", "large",
             14, 1, [0], payload_kind="discard", validation=_SC,
             tags=("discard",)))
    add(cell("discard-bash-w1-large-legacy-n4-w14", "legacy", "bash", "W1",
             "large", 14, 4, [0, 1, 2, 3], payload_kind="discard",
             validation=_SC, tags=("discard",)))
    add(cell("discard-bash-w1-large-dpl-n4-w14-q2M", "dpl", "bash", "W1",
             "large", 14, 4, [0, 1, 2, 3], q=Q_DEFAULT,
             payload_kind="discard", validation=_SC, tags=("discard",)))
    add(cell("discard-pylocked-w1-large-uma-w14", "uma", "python-locked",
             "W1", "large", 14, 1, [0], payload_kind="discard",
             validation=_SC, tags=("discard",)))
    add(cell("discard-pylocked-w1-large-dpl-n4-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             tags=("discard",)))

    # --- Cleanroom-exec DPL tier (added after THP tier: parent-RSS fork
    # tax elimination; launcher DPL v1 fresh-only, identity map) ---
    for variant, wname in (("light", "ML-LIGHT"), ("medium", "ML-MEDIUM")):
        fn = f"ml_process_{variant}"
        add(cell(f"cleanroom-pylocked-{wname.lower()}-p2g-legacy-n4-w28",
                 "legacy", "python-locked", wname, "p2g", 28, 4, [0, 1, 2, 3],
                 payload_kind="plugin_cleanroom", plugin_fn=fn,
                 validation=_SC, tags=("plugin", "cleanroom")))
        add(cell(f"cleanroom-pylocked-{wname.lower()}-p2g-dpl-n4-w28-q2M",
                 "dpl", "python-locked", wname, "p2g", 28, 4, [0, 1, 2, 3],
                 q=Q_DEFAULT, payload_kind="plugin_cleanroom", plugin_fn=fn,
                 validation=_SC, tags=("plugin", "cleanroom")))
    add(cell("cleanroom-pylocked-ml-medium-yyjson-p2g-dpl-n4-w28-q2M", "dpl",
             "python-locked", "ML-MEDIUM", "p2g", 28, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="plugin_cleanroom",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             tags=("plugin", "cleanroom", "yyjson")))

    # --- NUMA-blind DPL arm (Track 3, WO-NUMA-DPL-PRE-RENTAL-...-1) ---
    # Paired twins of the aware DPL cells below: identical shard count,
    # workers, Q, corpus, payload, timing -- only enforced placement
    # differs (no executor affinity/mempolicy, no scanner/indexer/
    # worker pinning).  The rental comparison isolates distributed
    # scheduling benefit from NUMA-locality benefit.  Blind semantics
    # are control measurements: blind != final architecture claim.
    add(cell("discard-pylocked-w1-large-dpl-blind-n4-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             placement="blind", tags=("discard", "numa-blind")))
    add(cell("discard-bash-w1-large-dpl-blind-n4-w14-q2M", "dpl", "bash",
             "W1", "large", 14, 4, [0, 1, 2, 3], q=Q_DEFAULT,
             payload_kind="discard", validation=_SC,
             placement="blind", tags=("discard", "numa-blind")))
    add(cell("plugin-pylocked-ml-light-p2g-dpl-blind-n4-w14-q2M", "dpl",
             "python-locked", "ML-LIGHT", "p2g", 14, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_light", validation=_SC,
             placement="blind", tags=("plugin", "numa-blind")))
    add(cell("plugin-bash-ml-light-p2g-dpl-blind-n4-w14-q2M", "dpl",
             "bash", "ML-LIGHT", "p2g", 14, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_light", validation=_SC,
             placement="blind", tags=("plugin", "numa-blind")))

    # --- Historical ML bench tier (Track 4): verbatim bench_ml_pipeline
    # in-process map() timing (its own time_it, warmup=1, trials=3),
    # 5M records/variant, workers=28.  One cell = one bench invocation
    # (light+medium+heavy plugin rows + medium yyjson row in evidence).
    # aware = bench CLI verbatim (isolate-child form); dpl = adapted
    # comparison (map kwargs injected, bench untouched), labeled.
    # reps=3: each rep is already a median-of-3 in-process; corpus
    # pregen (~7 min once) and framework-detection imports dominate
    # wall time, the bench's own timing is the headline metric.
    add(cell("histml-aware-w28", "mlbench", "python-locked", "ML-LIGHT",
             "p2g", 28, 4, [0, 1, 2, 3], validation=_SC,
             reps=3, timeout_s=1800,
             tags=("historical-ml", "mlbench")))
    add(cell("histml-dpl-w28", "mlbench", "python-locked", "ML-LIGHT",
             "p2g", 28, 4, [0, 1, 2, 3], q=Q_DEFAULT, validation=_SC,
             reps=3, timeout_s=1800,
             tags=("historical-ml", "mlbench", "dpl-adapted")))

    manifest = {
        "schema": "g8-benchmark-manifest/1",
        "source_commit": "1ba13bf372b08b9a3cab9e42f0da039f6189f5c1",
        "stage0_source_commit": "acdfa28581866ee0d4e231d8141d9530e10df949",
        "production_default_q_bytes": Q_DEFAULT,
        "sizes": SIZES,
        "cells": sorted(cells.values(), key=lambda c: c["benchmark_id"]),
    }
    return manifest


_BUCKETS = [("t64m", 64 * 2**20), ("t128m", 128 * 2**20),
            ("t256m", 256 * 2**20), ("t512m", 512 * 2**20),
            ("t1g", 1 * 2**30), ("t2g", 2 * 2**30),
            ("t4g", 4 * 2**30), ("t10g", 10 * 2**30),
            ("t20g", 20 * 2**30), ("t40g", 40 * 2**30)]


def _apply_runtime_target(cells, rates, rate_scale, target_s):
    """Bucket-sized inputs targeting ~target_s per rep (FULLDRY):
    per-cell bytes = rate * scale * target_s, log-nearest bucket,
    floor 256 MiB for multi-node cells (chunk-distribution stats),
    64 MiB otherwise. Stage0/mlbench cells untouched (their fixture/
    corpus sizing is not runner-fixture-driven). Returns used buckets."""
    import math
    import re as _re
    cell_rates = rates.get("cells", {})
    fallback = rates.get("fallback", {})

    def _norm(cid):
        # Rates were measured at dev topology/workers (e.g. n4-w28);
        # rental cells are n{chosen}-w192. Normalize node+worker
        # counts so the same workload class finds its rate.
        return _re.sub(r"-n\d+-w\d+", "-nN-wW", cid)

    norm_rates = {}
    for _cid, _r in cell_rates.items():
        norm_rates.setdefault(_norm(_cid), _r)
    used = {}
    for c in cells.values():
        if c["mode"] in ("stage0", "mlbench"):
            continue
        rate = cell_rates.get(c["benchmark_id"]) or \
            norm_rates.get(_norm(c["benchmark_id"]))
        if not rate:
            key = f"{c.get('payload_kind') or c['mode']}|{c['workload']}"
            rate = fallback.get(key)
        if not rate:
            continue
        target = rate * rate_scale * target_s
        floor = 256 * 2**20 if c.get("global_nodes", 1) > 1 else 64 * 2**20
        eligible = [(n, b) for n, b in _BUCKETS if b >= floor]
        name, nbytes = min(eligible,
                           key=lambda nb: abs(math.log(nb[1] / target)))
        c["size_class"] = name
        c["input_bytes"] = nbytes
        used[name] = nbytes
    return used


def _apply_mode_nodes(cells, phys_nodes, dpl_nodes, legacy_nodes):
    """Per-mode logical node-count override (C7a spot adaptation):
    post-pass rewrite of global_nodes/selected/ids for DPL-mode and
    legacy-mode cells. UMA/mlbench/stage0 untouched. Id collisions
    with pre-existing logical-spot cells (e.g. explicit n4 cells when
    chosen==4) dedupe keeping the first definition."""
    import re as _re
    if dpl_nodes is None and legacy_nodes is None:
        return cells
    dpl_nodes = dpl_nodes or phys_nodes
    legacy_nodes = legacy_nodes or phys_nodes
    out = {}
    for c in cells.values():
        mode = c["mode"]
        if mode == "dpl":
            chosen = dpl_nodes
        elif mode == "legacy":
            chosen = legacy_nodes
        else:
            chosen = None
        if chosen is not None and chosen != phys_nodes:
            c = dict(c)
            c["global_nodes"] = chosen
            c["selected_nodes"] = list(range(chosen))
            c["benchmark_id"] = _re.sub(
                rf"-n{phys_nodes}-w", f"-n{chosen}-w",
                c["benchmark_id"])
        out.setdefault(c["benchmark_id"], c)
    return out


def build_spot(cores=192, counts=(2, 4, 8), rates=None, rate_scale=1.0,
               target_s=5.0):
    """Node-count spot-test manifest (owner-directed, C7a rental):
    discard + yyjson x {legacy, dpl, dpl-zc} x counts, reps=3.
    Selection is per NUMA mode (see babysitter Phase 0.5). Blind is
    NOT spot-tested — it pairs with aware at the chosen DPL count in
    the main suite. Runtime-targeted when rates are supplied."""
    _SC = "self-consistent:rc0+cross-mode-sha-equality"
    base = build()
    cells = {}
    Q = Q_DEFAULT

    def add(c):
        cells[c["benchmark_id"]] = c

    for n in counts:
        sel = list(range(n))
        add(cell(f"spot-discard-legacy-n{n}-w{cores}", "legacy",
                 "python-locked", "W1", "large", cores, n, sel,
                 payload_kind="discard", validation=_SC, reps=3,
                 tags=("spot-test", "rental")))
        add(cell(f"spot-discard-dpl-n{n}-w{cores}", "dpl",
                 "python-locked", "W1", "large", cores, n, sel, q=Q,
                 payload_kind="discard", validation=_SC, reps=3,
                 tags=("spot-test", "rental")))
        add(cell(f"spot-discard-dplzc-n{n}-w{cores}", "dpl",
                 "python-locked", "W1", "large", cores, n, sel, q=Q,
                 payload_kind="discard", validation=_SC, reps=3,
                 zero_copy=True, tags=("spot-test", "zero-copy", "rental")))
        add(cell(f"spot-yyjson-legacy-n{n}-w{cores}", "legacy",
                 "python-locked", "ML-MEDIUM", "p2g", cores, n, sel,
                 payload_kind="plugin", plugin_fn="ml_process_medium_yyjson",
                 validation=_SC, reps=3, tags=("spot-test", "rental")))
        add(cell(f"spot-yyjson-dpl-n{n}-w{cores}", "dpl",
                 "python-locked", "ML-MEDIUM", "p2g", cores, n, sel, q=Q,
                 payload_kind="plugin", plugin_fn="ml_process_medium_yyjson",
                 validation=_SC, reps=3, tags=("spot-test", "rental")))
        add(cell(f"spot-yyjson-dplzc-n{n}-w{cores}", "dpl",
                 "python-locked", "ML-MEDIUM", "p2g", cores, n, sel, q=Q,
                 payload_kind="plugin", plugin_fn="ml_process_medium_yyjson",
                 validation=_SC, reps=3, zero_copy=True,
                 tags=("spot-test", "zero-copy", "rental")))
    sizes_used = {}
    if rates:
        sizes_used = _apply_runtime_target(cells, rates, rate_scale,
                                           target_s)
    out = dict(base)
    if sizes_used:
        out["sizes"] = dict(base["sizes"])
        out["sizes"].update(sizes_used)
    out["cells"] = sorted(cells.values(), key=lambda c: c["benchmark_id"])
    out["rental"] = {"cores": cores, "spot_test": True,
                     "counts": list(counts)}
    return out


def build_rental(cores=128, phys_nodes=2, runtime_target=False,
                 rates=None, rate_scale=1.0, target_s=5.0,
                 dpl_nodes=None, legacy_nodes=None):
    """Rental supplement (WO-NUMA-DPL-RENTAL-PREP-1): the full G8
    manifest plus rental-only cells for a dual-socket-class box.

    Topology model: `phys_nodes` physical NUMA nodes (NPS1: sockets).
    `@2`-style cells use selected=[0..phys_nodes-1] with
    global_nodes=phys_nodes; `@4` logical-oversubscription cells use
    global_nodes=4 (round-robin phys mapping by build_numa_map).
    Defaults reproduce the planned rental (2×64c NPS1).  The base
    manifest paths above are untouched; this only APPENDS cells.
    """
    _SC = "self-consistent:rc0+cross-mode-sha-equality"
    base = build()
    cells = {c["benchmark_id"]: c for c in base["cells"]}

    def add(c):
        cells[c["benchmark_id"]] = c

    P = list(range(phys_nodes))
    # --- @2 (physical) twins for discard/plugin headline cells ---
    add(cell("discard-pylocked-w1-large-dpl-n2-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             tags=("discard", "rental")))
    add(cell("discard-pylocked-w1-large-dpl-blind-n2-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             placement="blind", tags=("discard", "numa-blind", "rental")))
    add(cell("discard-bash-w1-large-dpl-n2-w14-q2M", "dpl", "bash",
             "W1", "large", 14, phys_nodes, P, q=Q_DEFAULT,
             payload_kind="discard", validation=_SC,
             tags=("discard", "rental")))
    add(cell("discard-bash-w1-large-dpl-blind-n2-w14-q2M", "dpl", "bash",
             "W1", "large", 14, phys_nodes, P, q=Q_DEFAULT,
             payload_kind="discard", validation=_SC, placement="blind",
             tags=("discard", "numa-blind", "rental")))
    add(cell("plugin-pylocked-ml-light-p2g-legacy-n2-w14", "legacy",
             "python-locked", "ML-LIGHT", "p2g", 14, phys_nodes, P,
             payload_kind="plugin", plugin_fn="ml_process_light",
             validation=_SC, tags=("plugin", "rental")))
    add(cell("plugin-pylocked-ml-light-p2g-dpl-n2-w14-q2M", "dpl",
             "python-locked", "ML-LIGHT", "p2g", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_light", validation=_SC,
             tags=("plugin", "rental")))
    add(cell("plugin-pylocked-ml-light-p2g-dpl-blind-n2-w14-q2M", "dpl",
             "python-locked", "ML-LIGHT", "p2g", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_light", validation=_SC,
             placement="blind", tags=("plugin", "numa-blind", "rental")))
    add(cell("plugin-pylocked-ml-medium-yyjson-p2g-dpl-n2-w14-q2M", "dpl",
             "python-locked", "ML-MEDIUM", "p2g", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             tags=("plugin", "yyjson", "rental")))
    add(cell("plugin-pylocked-ml-medium-yyjson-p2g-dpl-blind-n2-w14-q2M",
             "dpl", "python-locked", "ML-MEDIUM", "p2g", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             placement="blind",
             tags=("plugin", "yyjson", "numa-blind", "rental")))

    # --- Worker scaling (reps=3: each rep is a full-size run) ---
    levels = sorted({28, cores // 2, cores, 2 * cores})
    for W in levels:
        add(cell(f"wscale-pylocked-discard-legacy-n{phys_nodes}-w{W}",
                 "legacy", "python-locked", "W1", "large", W,
                 phys_nodes, P, payload_kind="discard", validation=_SC,
                 reps=3, tags=("discard", "worker-scaling", "rental")))
        add(cell(f"wscale-pylocked-discard-dpl-n{phys_nodes}-w{W}",
                 "dpl", "python-locked", "W1", "large", W,
                 phys_nodes, P, q=Q_DEFAULT, payload_kind="discard",
                 validation=_SC, reps=3,
                 tags=("discard", "worker-scaling", "rental")))
        add(cell(f"wscale-pylocked-discard-dpl-blind-n{phys_nodes}-w{W}",
                 "dpl", "python-locked", "W1", "large", W,
                 phys_nodes, P, q=Q_DEFAULT, payload_kind="discard",
                 validation=_SC, placement="blind", reps=3,
                 tags=("discard", "worker-scaling", "numa-blind",
                       "rental")))
        for mode_name, placement in (("dpl", "aware"),
                                     ("dpl-blind", "blind")):
            add(cell(f"wscale-pylocked-yyjson-{mode_name}-n{phys_nodes}-w{W}",
                     "dpl", "python-locked", "ML-MEDIUM", "p2g", W,
                     phys_nodes, P, q=Q_DEFAULT, payload_kind="plugin",
                     plugin_fn="ml_process_medium_yyjson",
                     validation=_SC, placement=placement, reps=3,
                     tags=("plugin", "yyjson", "worker-scaling",
                           "rental")))
    # @4-logical spots at w=cores (granularity readout)
    add(cell(f"wscale-pylocked-discard-dpl-n4-w{cores}", "dpl",
             "python-locked", "W1", "large", cores, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="discard", validation=_SC, reps=3,
             tags=("discard", "worker-scaling", "rental")))
    add(cell(f"wscale-pylocked-discard-dpl-blind-n4-w{cores}", "dpl",
             "python-locked", "W1", "large", cores, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             placement="blind", reps=3,
             tags=("discard", "worker-scaling", "numa-blind", "rental")))
    add(cell(f"wscale-pylocked-yyjson-dpl-blind-n4-w{cores}", "dpl",
             "python-locked", "ML-MEDIUM", "p2g", cores, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             placement="blind", reps=3,
             tags=("plugin", "yyjson", "worker-scaling", "numa-blind",
                   "rental")))

    # --- Q sweep, blind/aware pairs (primary @phys, extremes @4) ---
    for Q in (262144, 1048576, 2097152, 4194304, 8388608, 16777216):
        qk = Q // 1024
        add(cell(f"qsweep2-pylocked-discard-dpl-n{phys_nodes}-w{cores}-q{qk}K",
                 "dpl", "python-locked", "W1", "large", cores,
                 phys_nodes, P, q=Q, payload_kind="discard",
                 validation=_SC, reps=3,
                 tags=("discard", "q-sweep", "rental")))
        add(cell(f"qsweep2-pylocked-discard-dpl-blind-n{phys_nodes}-w{cores}-q{qk}K",
                 "dpl", "python-locked", "W1", "large", cores,
                 phys_nodes, P, q=Q, payload_kind="discard",
                 validation=_SC, placement="blind", reps=3,
                 tags=("discard", "q-sweep", "numa-blind", "rental")))
    for Q in (262144, 2097152, 16777216):
        qk = Q // 1024
        for mode_name, placement in (("dpl", "aware"),
                                     ("dpl-blind", "blind")):
            add(cell(f"qsweep2-pylocked-yyjson-{mode_name}-n{phys_nodes}-w{cores}-q{qk}K",
                     "dpl", "python-locked", "ML-MEDIUM", "p2g", cores,
                     phys_nodes, P, q=Q, payload_kind="plugin",
                     plugin_fn="ml_process_medium_yyjson",
                     validation=_SC, placement=placement, reps=3,
                     tags=("plugin", "yyjson", "q-sweep", "rental")))
    for Q in (262144, 16777216):
        qk = Q // 1024
        for mode_name, placement in (("dpl", "aware"),
                                     ("dpl-blind", "blind")):
            add(cell(f"qsweep2-pylocked-discard-{mode_name}-n4-w{cores}-q{qk}K",
                     "dpl", "python-locked", "W1", "large", cores, 4,
                     [0, 1, 2, 3], q=Q, payload_kind="discard",
                     validation=_SC, placement=placement, reps=3,
                     tags=("discard", "q-sweep", "rental")))

    # --- Zero-copy transfer twins (rental-prep; placement-orthogonal) ---
    add(cell("discard-pylocked-w1-large-dpl-zc-n2-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             zero_copy=True, tags=("discard", "zero-copy", "rental")))
    add(cell("discard-pylocked-w1-large-dpl-blind-zc-n2-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             placement="blind", zero_copy=True,
             tags=("discard", "zero-copy", "numa-blind", "rental")))
    add(cell(f"discard-pylocked-w1-large-dpl-zc-n{phys_nodes}-w{cores}-q2M",
             "dpl", "python-locked", "W1", "large", cores, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             zero_copy=True, tags=("discard", "zero-copy", "rental")))
    add(cell(f"plugin-pylocked-yyjson-dpl-zc-n{phys_nodes}-w{cores}-q2M",
             "dpl", "python-locked", "ML-MEDIUM", "p2g", cores,
             phys_nodes, P, q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             zero_copy=True, tags=("plugin", "yyjson", "zero-copy",
                                   "rental")))

    # --- Pread-only twins (FULLDRY reviewer addition): parallel
    # explicit-offset pread transfer, no CFR/splice rungs — the
    # file-input challenger when CFR EXDEs into the memfd (attested
    # zero_copy=2). Mutually exclusive with zero_copy. ---
    add(cell(f"discard-pylocked-w1-large-dpl-pread-n{phys_nodes}-w{cores}-q2M",
             "dpl", "python-locked", "W1", "large", cores, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             pread_only=True, tags=("discard", "pread", "rental")))
    add(cell(f"discard-pylocked-w1-large-dpl-pinonly-n{phys_nodes}-w{cores}-q2M",
             "dpl", "python-locked", "W1", "large", cores, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             placement="pinonly", pin_only=True,
             tags=("discard", "pin-only", "rental")))
    add(cell(f"plugin-pylocked-yyjson-dpl-pread-n{phys_nodes}-w{cores}-q2M",
             "dpl", "python-locked", "ML-MEDIUM", "p2g", cores,
             phys_nodes, P, q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             pread_only=True, tags=("plugin", "yyjson", "pread",
                                    "rental")))

    # --- Zero-copy @4 twins + w28 matrix completion (dry-run driven:
    # enables the full {aware,blind} x {readwrite,zc} x {@2,@4} x
    # {w14,w28} discard matrix the rental core already implies) ---
    add(cell("discard-pylocked-w1-large-dpl-zc-n4-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             zero_copy=True, tags=("discard", "zero-copy", "rental")))
    add(cell("discard-pylocked-w1-large-dpl-blind-zc-n4-w14-q2M", "dpl",
             "python-locked", "W1", "large", 14, 4, [0, 1, 2, 3],
             q=Q_DEFAULT, payload_kind="discard", validation=_SC,
             placement="blind", zero_copy=True,
             tags=("discard", "zero-copy", "numa-blind", "rental")))
    for mode_name, placement, zc in (("dpl", "aware", False),
                                     ("dpl-blind", "blind", False),
                                     ("dpl-zc", "aware", True),
                                     ("dpl-blind-zc", "blind", True)):
        add(cell(f"wscale-pylocked-discard-{mode_name}-n2-w28",
                 "dpl", "python-locked", "W1", "large", 28,
                 phys_nodes, P, q=Q_DEFAULT, payload_kind="discard",
                 validation=_SC, placement=placement, zero_copy=zc,
                 reps=3, tags=("discard", "worker-scaling", "rental")))
        add(cell(f"wscale-pylocked-discard-{mode_name}-n4-w28",
                 "dpl", "python-locked", "W1", "large", 28, 4,
                 [0, 1, 2, 3], q=Q_DEFAULT, payload_kind="discard",
                 validation=_SC, placement=placement, zero_copy=zc,
                 reps=3, tags=("discard", "worker-scaling", "rental")))

    # --- Tier-2 prep (WO-NUMA-DPL-RENTAL-PREP-2): factorial completion
    # + synthetic plugins + input placement. Light-plugin ZC twins
    # complete {aware,blind} x {copy,zc} @phys for ml-light (the yyjson
    # pair existed only aware-zc); yyjson blind-zc completes it @cores.
    add(cell(f"plugin-pylocked-ml-light-p2g-dpl-zc-n{phys_nodes}-w14-q2M",
             "dpl", "python-locked", "ML-LIGHT", "p2g", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_light", validation=_SC, zero_copy=True,
             tags=("plugin", "zero-copy", "rental")))
    add(cell(f"plugin-pylocked-ml-light-p2g-dpl-blind-zc-n{phys_nodes}-w14-q2M",
             "dpl", "python-locked", "ML-LIGHT", "p2g", 14, phys_nodes, P,
             q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_light", validation=_SC,
             placement="blind", zero_copy=True,
             tags=("plugin", "zero-copy", "numa-blind", "rental")))
    add(cell(f"plugin-pylocked-yyjson-dpl-blind-zc-n{phys_nodes}-w{cores}-q2M",
             "dpl", "python-locked", "ML-MEDIUM", "p2g", cores, phys_nodes,
             P, q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             placement="blind", zero_copy=True,
             tags=("plugin", "yyjson", "zero-copy", "numa-blind", "rental")))
    # Synthetic memcpy/compute plugins (ml_plugin_synth.c): same bytes
    # moved, per-byte ALU differs; w=cores vs the wscale levels above
    # reads the SMT axis. Output == input (exact-sha validation).
    for fn, label in (("synth_memcpy", "memcpy"), ("synth_compute", "compute")):
        add(cell(f"synth-{label}-pylocked-w1-large-dpl-n{phys_nodes}-w{cores}-q2M",
                 "dpl", "python-locked", "W1", "large", cores, phys_nodes,
                 P, q=Q_DEFAULT, payload_kind="plugin", plugin_fn=fn,
                 validation=_SC, reps=3,
                 tags=("plugin", "synthetic", "rental")))
        add(cell(f"synth-{label}-pylocked-w1-large-dpl-blind-n{phys_nodes}-w{cores}-q2M",
                 "dpl", "python-locked", "W1", "large", cores, phys_nodes,
                 P, q=Q_DEFAULT, payload_kind="plugin", plugin_fn=fn,
                 validation=_SC, placement="blind", reps=3,
                 tags=("plugin", "synthetic", "numa-blind", "rental")))
        # Pin-only arm (FULLDRY review addition): affinity applies,
        # set_mempolicy denied EPERM via LD_PRELOAD shim (runner-side).
        # locality = aware - pinonly; scheduling = pinonly - blind.
        add(cell(f"synth-{label}-pylocked-w1-large-dpl-pinonly-n{phys_nodes}-w{cores}-q2M",
                 "dpl", "python-locked", "W1", "large", cores, phys_nodes,
                 P, q=Q_DEFAULT, payload_kind="plugin", plugin_fn=fn,
                 validation=_SC, placement="pinonly", pin_only=True, reps=3,
                 tags=("plugin", "synthetic", "pin-only", "rental")))
        add(cell(f"synth-{label}-pylocked-w1-large-legacy-n{phys_nodes}-w{cores}",
                 "legacy", "python-locked", "W1", "large", cores,
                 phys_nodes, P, payload_kind="plugin", plugin_fn=fn,
                 validation=_SC, reps=3,
                 tags=("plugin", "synthetic", "rental")))
        # SMT axis (prep-2 long validation): synth at 2x cores reads
        # whether the second hyperthread helps memcpy-bound vs
        # compute-bound payloads (runbook S10 criterion 5).
        add(cell(f"synth-{label}-pylocked-w1-large-dpl-n{phys_nodes}-w{2*cores}-q2M",
                 "dpl", "python-locked", "W1", "large", 2 * cores,
                 phys_nodes, P, q=Q_DEFAULT, payload_kind="plugin",
                 plugin_fn=fn, validation=_SC, reps=3,
                 tags=("plugin", "synthetic", "rental", "smt")))
    # Input placement control: identical fixture bytes on block storage
    # ($G8_FIXTURE_DIR_BLOCK in the runner) vs the tmpfs default, warm
    # and cold (drop_caches per rep, recorded). Answers whether tmpfs
    # headline cells flatter file-input paths. Content-identical, so
    # expected hashes are shared with the tmpfs cells.
    for mode_name, placement, cm in (("dpl", "aware", "warm"),
                                     ("dpl-blind", "blind", "warm"),
                                     ("dpl", "aware", "cold"),
                                     ("dpl-blind", "blind", "cold")):
        add(cell(f"inputplace-pylocked-discard-{mode_name}-block-{cm}-n{phys_nodes}-w{cores}-q2M",
                 "dpl", "python-locked", "W1", "large", cores, phys_nodes,
                 P, q=Q_DEFAULT, payload_kind="discard", validation=_SC,
                 placement=placement, input_placement="block",
                 cache_mode=cm, reps=3,
                 tags=("discard", "rental", "input-placement")
                 + (("cache-cold",) if cm == "cold" else ())))
    add(cell(f"inputplace-pylocked-yyjson-dpl-block-warm-n{phys_nodes}-w{cores}-q2M",
             "dpl", "python-locked", "ML-MEDIUM", "p2g", cores, phys_nodes,
             P, q=Q_DEFAULT, payload_kind="plugin",
             plugin_fn="ml_process_medium_yyjson", validation=_SC,
             input_placement="block", cache_mode="warm", reps=3,
             tags=("plugin", "yyjson", "rental", "input-placement")))

    # --- Histml DPL at physical node count (same-topology pair) ---
    add(cell("histml-dpl2-w28", "mlbench", "python-locked", "ML-LIGHT",
             "p2g", 28, phys_nodes, P, q=Q_DEFAULT, validation=_SC,
             reps=3, timeout_s=1800, ml_system="forkrun-plugin",
             tags=("historical-ml", "mlbench", "dpl-adapted",
                   "dpl-nodes2", "rental")))

    # --- Competitor tier (verbatim bench systems via wrapper) ---
    # serial is single-core Python: at 5M records the heavy variant
    # alone is ~60-75 min per bench invocation (measured 6.6k rec/s
    # at 200k smoke).  One invocation (bench-internal median-of-3 +
    # warmup) with a 7200 s cap; reps=2 would double that for little
    # information.  Documented trade-off, applied to serial only.
    # Serial scoped to the light variant only (prep-2): full-variant
    # serial at 5M records costs ~1h+ of the T+20h budget (heavy alone
    # ~50min at measured serial rates) for a baseline whose qualitative
    # result is already known. Light is the manifest's headline row.
    add(cell("histml-comp-serial-w28", "mlbench", "python-locked",
             "ML-LIGHT", "p2g", 28, phys_nodes, P, validation=_SC,
             reps=1, timeout_s=7200, ml_system="serial",
             ml_variants="light",
             tags=("historical-ml", "mlbench", "competitor", "rental")))
    # Timeouts 1800->3600 (FULLDRY: first invocation incl. corpus
    # pregen measurably exceeded 1800 s and was SIGKILLed; warm
    # invocations ~9-18 min). Serial 7200 per babysitter text.
    for sysname, label in (("pool", "pool"), ("executor", "executor"),
                           ("forkrun", "forkrun-udf"),
                           ("hf_datasets", "hf"), ("rayfast", "rayfast")):
        # rayfast skips the heavy variant BY DESIGN in the bench (C
        # burn-loop calibration meaningless there) -> scope it or the
        # runner's _min_rows=3 integrity bar can never pass (FULLDRY
        # smoke-verified: 2 exact rows, integrity False).
        _mv = "light,medium" if sysname == "rayfast" else None
        add(cell(f"histml-comp-{label}-w28", "mlbench", "python-locked",
                 "ML-LIGHT", "p2g", 28, phys_nodes, P, validation=_SC,
                 reps=2, timeout_s=3600, ml_system=sysname,
                 ml_variants=_mv,
                 tags=("historical-ml", "mlbench", "competitor",
                       "rental")))
    for sysname, label in (("pool", "pool"), ("executor", "executor")):
        add(cell(f"histml-comp-{label}-w{cores}", "mlbench",
                 "python-locked", "ML-LIGHT", "p2g", cores, phys_nodes, P,
                 validation=_SC, reps=2, timeout_s=3600,
                 ml_system=sysname,
                 tags=("historical-ml", "mlbench", "competitor",
                       "rental")))
    add(cell("histml-comp-ray-w28", "mlbench", "python-locked", "ML-LIGHT",
             "p2g", 28, phys_nodes, P, validation=_SC, reps=2,
             timeout_s=3600, mandatory=False, ml_system="ray",
             tags=("historical-ml", "mlbench", "competitor", "rental")))
    # Native systems (FULLDRY reviewer addition): bench_native runs the
    # medium variant only, hence ml_variants="medium" (_min_rows=1).
    for sysname in ("polars", "duckdb"):
        add(cell(f"histml-comp-{sysname}-w28", "mlbench", "python-locked",
                 "ML-LIGHT", "p2g", 28, phys_nodes, P, validation=_SC,
                 reps=2, timeout_s=3600, ml_system=sysname,
                 ml_variants="medium",
                 tags=("historical-ml", "mlbench", "competitor",
                       "rental")))

    cells = _apply_mode_nodes(cells, phys_nodes, dpl_nodes,
                              legacy_nodes)

    # Stable campaign-selection tags (FULLDRY round-4 review fix):
    # runtime-targeting rewrites size_class to bucket names, which
    # silently broke babysitter selectors keyed on large/p2g (Phase 2
    # core matched only histml cells; pipe matched NOTHING and the
    # runner treated empty --cells as unfiltered). Phase eligibility
    # is therefore stamped from PRE-targeting metadata here; the
    # babysitter selects on tags, never on size_class.
    for _c in cells.values():
        _i = _c["benchmark_id"]
        _core = (_c["mode"] != "stage0"
                 and not _i.startswith(("wscale-", "qsweep2-"))
                 and (_i.startswith("histml-")
                      or _c.get("size_class") in ("large", "p2g")))
        # pread_only excluded: DPL rejects pread-v1 on pipe input at
        # entry (explicit-offset reads need a seekable source), so a
        # pread pipe cell could only fail. ZC-on-pipe is valid+desired.
        _pipe = _c["mode"] not in ("stage0", "mlbench") \
            and not _i.startswith(("wscale-", "qsweep2-", "histml-")) \
            and "inputplace" not in _i \
            and not _c.get("pread_only") \
            and _c.get("payload_kind") in ("discard", "plugin") \
            and (_c.get("size_class") == "large"
                 or (_c.get("size_class") == "p2g"
                     and ("ml-light" in _i or "yyjson" in _i)))
        _tags = set(_c.get("tags") or [])
        if _core:
            _tags.add("phase-core")
        if _pipe:
            _tags.add("phase-pipe")
        if _c["mode"] != "stage0" and _c.get("size_class") == "medium":
            _tags.add("phase-medium")
        _c["tags"] = sorted(_tags)

    sizes_used = {}
    if runtime_target and rates:
        sizes_used = _apply_runtime_target(cells, rates, rate_scale,
                                           target_s)
    out = dict(base)
    if sizes_used:
        out["sizes"] = dict(base["sizes"])
        out["sizes"].update(sizes_used)
    out["cells"] = sorted(cells.values(),
                          key=lambda c: c["benchmark_id"])
    out["rental"] = {"cores": cores, "phys_nodes": phys_nodes,
                     "dpl_nodes": dpl_nodes or phys_nodes,
                     "legacy_nodes": legacy_nodes or phys_nodes,
                     "worker_levels": levels,
                     "note": "base G8 manifest plus rental supplement; "
                             "see WO-NUMA-DPL-RENTAL-PREP-1"}
    if runtime_target and rates:
        out["rental"]["runtime_targeted"] = {
            "target_s": target_s, "rate_scale": rate_scale,
            "rates_source": rates.get("source", "supplied")}
    try:
        import subprocess as _sp
        head = _sp.run(["git", "rev-parse", "HEAD"], capture_output=True,
                       text=True, timeout=10).stdout.strip()
        if len(head) >= 40:
            out["source_commit"] = head
    except Exception:
        pass
    return out


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--rental", action="store_true",
                    help="emit the rental supplement manifest instead "
                         "of the default G8 manifest")
    ap.add_argument("--cores", type=int, default=128)
    ap.add_argument("--phys-nodes", type=int, default=2)
    ap.add_argument("--out", default=None)
    ap.add_argument("--runtime-target", action="store_true",
                    help="rental only: size inputs per cell for a "
                         "~target-s rep (bucketed) from --rates medians")
    ap.add_argument("--rates", default=None,
                    help="rates JSON (cells/fallback median Bps map)")
    ap.add_argument("--rate-scale", type=float, default=1.0,
                    help="scale rates to the target box (e.g. rental "
                         "STREAM payload / dev STREAM payload)")
    ap.add_argument("--target-s", type=float, default=5.0)
    ap.add_argument("--dpl-nodes", type=int, default=None,
                    help="rental only: logical node count for DPL-mode "
                         "cells (from spot test; default = phys-nodes)")
    ap.add_argument("--legacy-nodes", type=int, default=None,
                    help="rental only: logical node count for legacy-mode "
                         "cells (from spot test; default = phys-nodes)")
    ap.add_argument("--spot-test", action="store_true",
                    help="emit the node-count spot-test manifest only "
                         "(discard+yyjson x legacy/dpl/dpl-zc x @2/@4/@8)")
    args = ap.parse_args(argv)
    if args.spot_test:
        _rates = None
        if args.rates:
            import json as _json
            _rates = _json.load(open(args.rates))
        m = build_spot(cores=args.cores, rates=_rates,
                       rate_scale=args.rate_scale, target_s=args.target_s)
        out_path = args.out or os.path.join(
            os.path.dirname(os.path.abspath(__file__)),
            "BENCHMARK_MANIFEST_SPOT.json")
    elif args.rental:
        _rates = None
        if args.runtime_target:
            if not args.rates:
                ap.error("--runtime-target requires --rates")
            import json as _json
            _rates = _json.load(open(args.rates))
        m = build_rental(cores=args.cores, phys_nodes=args.phys_nodes,
                         runtime_target=args.runtime_target, rates=_rates,
                         rate_scale=args.rate_scale, target_s=args.target_s,
                         dpl_nodes=args.dpl_nodes,
                         legacy_nodes=args.legacy_nodes)
        out_path = args.out or os.path.join(
            os.path.dirname(os.path.abspath(__file__)),
            "BENCHMARK_MANIFEST_RENTAL.json")
    else:
        m = build()
        out_path = args.out or OUT
    # Rental/spot manifests carry fixture sizes that must fit the 40%
    # live-set memory budget; refuse before any expensive generation
    # (base deterministic manifest generation stays host-independent).
    if args.rental or args.spot_test:
        _chk = _rg.check_fixture_memory(
            m["cells"],
            target_s=(args.target_s
                      if (args.runtime_target or args.spot_test) else None))
        _live, _detail = _rg.fixture_live_bytes(m["cells"])
        print(f"fixture live set: {len(_detail)} fixtures, "
              f"~{_chk['live_gib']} GiB; available memory "
              f"{_chk['available_gib']} GiB ({_chk['available_source']}), "
              f"40% limit {_chk['limit_gib']} GiB -> "
              f"{'OK' if _chk['ok'] else 'OVER BUDGET'}")
        if not _chk["ok"]:
            print("FATAL: " + _chk["message"], file=sys.stderr)
            raise SystemExit(2)
    with open(out_path, "w") as f:
        json.dump(m, f, indent=1)
        f.write("\n")
    print(f"wrote {out_path}: {len(m['cells'])} cells")


if __name__ == "__main__":
    main()
