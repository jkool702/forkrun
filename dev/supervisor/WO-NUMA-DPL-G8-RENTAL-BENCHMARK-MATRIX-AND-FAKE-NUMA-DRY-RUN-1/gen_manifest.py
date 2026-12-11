#!/usr/bin/env python3
"""Generate BENCHMARK_MANIFEST.json (canonical G8 cell list).

Deterministic: same inputs -> same manifest. The runner
(run_g8_benchmarks.py) generates every command from this manifest;
no handwritten command lists elsewhere (runbook references cell ids).
"""
import json
import os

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
         validation=None, placement="aware", reps=None, timeout_s=None):
    return {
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
        "validation": validation or "sha256-exact-vs-expected-transform",
        "payload_kind": payload_kind,
        "plugin_fn": plugin_fn,
        "mandatory": mandatory,
        "placement": placement,
        "tags": sorted(set(tags)),
    }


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


def main():
    m = build()
    with open(OUT, "w") as f:
        json.dump(m, f, indent=1)
        f.write("\n")
    print(f"wrote {OUT}: {len(m['cells'])} cells")


if __name__ == "__main__":
    main()
