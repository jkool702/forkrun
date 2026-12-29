#!/usr/bin/env python3
"""Regression tests: G8 fixture-memory, scratch/quota, THP/expected,
timeout snapshot diagnostics, and ML-corpus repair guards."""
import errno
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
G8 = os.path.dirname(HERE)
sys.path.insert(0, G8)
import resource_guard as rg


def _load(name, filename):
    spec = importlib.util.spec_from_file_location(name,
                                                  os.path.join(HERE, filename))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# --- fixture live-set memory budget (unit + CLI refusal) ---
cells = [
    {"mode": "dpl", "workload": "W1", "size_class": "t40g",
     "input_bytes": 40 * 2**30},
    {"mode": "dpl", "workload": "W1", "size_class": "t40g",
     "input_bytes": 40 * 2**30},
    {"mode": "plugin", "workload": "W2", "size_class": "t20g",
     "input_bytes": 20 * 2**30},
]
fake_mem = {"available_bytes": 200 * 2**30, "available_gib": 200.0,
            "available_source": "unit"}
with mock.patch.object(rg, "available_memory_bytes", return_value=fake_mem):
    ok = rg.check_fixture_memory(cells, target_s=5)
assert ok["ok"] and ok["live_bytes"] == 60 * 2**30, ok
fake_small = {"available_bytes": 100 * 2**30, "available_gib": 100.0,
              "available_source": "unit"}
with mock.patch.object(rg, "available_memory_bytes", return_value=fake_small):
    bad = rg.check_fixture_memory(cells, target_s=5)
assert not bad["ok"], bad
assert "exceeds 40%" in bad["message"] and "--target-s" in bad["message"], bad
assert "suggested_target_s" in bad, bad

with tempfile.TemporaryDirectory() as td:
    out = os.path.join(td, "over.json")
    p = subprocess.run(
        [sys.executable, os.path.join(G8, "gen_manifest.py"),
         "--rental", "--cores", "192", "--phys-nodes", "4",
         "--runtime-target", "--rates",
         os.path.join(G8, "fulldry_cell_rates.json"),
         "--rate-scale", "5", "--target-s", "5", "--out", out],
        capture_output=True, text=True, timeout=120)
    assert p.returncode != 0, (p.returncode, p.stdout[-500:])
    assert not os.path.exists(out), "over-budget manifest was written"
    assert "exceeds 40%" in p.stderr and "--target-s" in p.stderr, \
        p.stderr[-1000:]

# --- scratch / quota / inode preflight ---
fake_fs = {"path": "/tmp/x", "probe_path": "/tmp", "free_bytes": 10**9,
           "total_bytes": 10**10, "free_inodes": 100, "total_inodes": 1000,
           "free_gib": 1.0, "total_gib": 10.0,
           "backing_fs": {"fstype": "ext4", "mount": "/", "options": []}}
with mock.patch.object(rg, "disk_stats", return_value=fake_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": False,
                                        "reason": "units"}):
    sc = rg.check_scratch("/tmp/out", cells)
assert not sc["ok"] and "free bytes" in sc["message"], sc
assert "quota" in sc and "required_inodes" in sc, sc
big_fs = dict(fake_fs, free_bytes=100 * 2**30, free_inodes=100000)
with mock.patch.object(rg, "disk_stats", return_value=big_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": False,
                                        "reason": "units"}):
    ok_sc = rg.check_scratch("/tmp/out", cells)
assert ok_sc["ok"], ok_sc
low_ino = dict(big_fs, free_inodes=10)
with mock.patch.object(rg, "disk_stats", return_value=low_ino), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": False,
                                        "reason": "units"}):
    bad_ino = rg.check_scratch("/tmp/out", cells)
assert not bad_ino["ok"] and "free inodes" in bad_ino["message"], bad_ino

# Non-tmpfs fixture placement (block) preflight: same free-space/inode
# decision helper, distinct live-set requirement.
with mock.patch.object(rg, "disk_stats", return_value=big_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": False,
                                        "reason": "units"}):
    b_ok = rg.check_fixture_disk("/block", cells)
assert b_ok["ok"] and b_ok["estimated_fixture_bytes"] == 60 * 2**30, b_ok
with mock.patch.object(rg, "disk_stats", return_value=fake_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": False,
                                        "reason": "units"}):
    b_bad = rg.check_fixture_disk("/block", cells)
assert not b_bad["ok"] and "fixture budget insufficient" in b_bad["message"], b_bad

e_q = rg.io_error_diagnostic("runs.jsonl", OSError(errno.EDQUOT, "quota"))
e_s = rg.io_error_diagnostic("runs.jsonl", OSError(errno.ENOSPC, "full"))
assert "quota" in e_q and "runs.jsonl" in e_q, e_q
assert "free space" in e_s and e_s != e_q, (e_q, e_s)

# --- THP expected vs effective ---
with mock.patch.object(rg, "_read_raw",
                       side_effect=lambda p: ("[always] selected"
                                              if p.endswith("/enabled")
                                              else "[always] enabled")):
    assert rg.thp_state("always")["ok"]
    a = rg.thp_state("never")
    assert not a["ok"] and "expects [never]" in a["message"], a
# Runner fails before fixture/output work when THP tier mismatches.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(G8)))
man_path = os.path.join(G8, "BENCHMARK_MANIFEST_RENTAL.json")
man = json.load(open(man_path))
first_cid = next(c["benchmark_id"] for c in man["cells"]
                 if c["mode"] not in ("stage0", "mlbench"))
eff = rg.thp_state()["thp_effective"]
wrong = "never" if eff != "never" else "always"
with tempfile.TemporaryDirectory() as td:
    outdir = os.path.join(td, "should-not-exist")
    p = subprocess.run(
        [sys.executable, os.path.join(G8, "run_g8_benchmarks.py"),
         "--manifest", man_path, "--outdir", outdir, "--section",
         "production", "--cells", first_cid,
         "--thp-expected", wrong],
        capture_output=True, text=True, timeout=120)
    assert p.returncode != 0, (p.returncode, p.stdout[-500:])
    assert "THP effective state" in p.stderr, p.stderr[-1000:]
    assert not os.path.exists(outdir), "outdir created despite THP mismatch"

# Runner fixture-memory gate refuses before outdir/fixture creation.
small_man = {
    "sizes": {"huge": 1 << 50},
    "source_commit": "test", "stage0_source_commit": "test",
    "cells": [{
        "benchmark_id": "c-huge", "mode": "dpl", "frontend": "python-locked",
        "workload": "W1", "size_class": "huge", "input_bytes": 1 << 50,
        "workers": 1, "global_nodes": 1, "selected_nodes": [0],
        "q_bytes": 2097152, "warmup": 1, "reps": 1, "timeout_s": 10,
        "validation": "self-consistent:rc0", "payload_kind": "discard",
        "placement": "aware", "tags": [],
    }],
}
with tempfile.TemporaryDirectory() as td:
    mp = os.path.join(td, "m.json")
    with open(mp, "w") as fh:
        json.dump(small_man, fh)
    outdir = os.path.join(td, "should-not-exist")
    p = subprocess.run(
        [sys.executable, os.path.join(G8, "run_g8_benchmarks.py"),
         "--manifest", mp, "--outdir", outdir, "--section", "production",
         "--cells", "c-huge"],
        capture_output=True, text=True, timeout=120)
    assert p.returncode != 0, (p.returncode, p.stdout[-500:])
    assert "exceeds 40%" in p.stderr, p.stderr[-1000:]
    assert not os.path.exists(outdir), "outdir created despite memory gate"

# --- timeout diagnostic snapshot + containment ---
runner = _load("runner_g8", "../run_g8_benchmarks.py")
fd_ok = runner._runner_fd_preflight([
    {"benchmark_id": "x", "workers": 1, "global_nodes": 1}])
assert fd_ok["ok"] and fd_ok["required"] > 0, fd_ok
with tempfile.NamedTemporaryFile(delete=False) as ef:
    err_path = ef.name
try:
    with open(err_path, "wb") as ef:
        rc, ev, _ = runner._run_timed(
            [sys.executable, "-c",
             "import sys,time; print('stall-hint',file=sys.stderr,flush=True);"
             "time.sleep(5)"],
            dict(os.environ), 0.3, ef)
    assert rc != 0
    assert "timeout_snapshot" in ev and ev["timeout_snapshot"], ev
    snap = ev["timeout_snapshot"][0]
    assert snap.get("pid") and "cmdline" in snap, snap
    assert "stall-hint" in ev.get("timeout_stderr_tail", ""), ev
    assert ev.get("unwind") in ("sigint-graceful", "sigkill-after-grace"), ev
finally:
    try:
        os.unlink(err_path)
    except OSError:
        pass

# --- ML corpus incomplete-pregen repair (fake bench, no real corpus) ---
ml = _load("mltier_g8", "../run_ml_bench_tier.py")
with tempfile.TemporaryDirectory() as td:
    partial = os.path.join(td, "ml_light.jsonl")
    with open(partial, "w") as fh:
        fh.write("one\ntwo\n")  # truncated pregen

    def fake_run(argv, **kw):
        assert "__pregen__" in argv
        with open(os.path.join(td, "ml_light.jsonl"), "w") as fh:
            for i in range(5):
                fh.write('{"i":%d}\n' % i)
        return subprocess.CompletedProcess(argv, 0, "", "")

    with mock.patch.object(ml.subprocess, "run", side_effect=fake_run):
        rc, err, need = ml._validate_or_repair_corpora(td, ["light"], 5)
    assert rc == 0 and err is None and need == ["light"], (rc, err, need)
    assert os.path.exists(os.path.join(td, ".ml_corpus_manifest.json"))
    calls = []
    with mock.patch.object(ml.subprocess, "run",
                           side_effect=lambda *a, **k: calls.append(a)):
        rc, err, need = ml._validate_or_repair_corpora(td, ["light"], 5)
    assert rc == 0 and need == [] and not calls, (rc, need, calls)
    with open(os.path.join(td, "ml_light.jsonl"), "a") as fh:
        fh.write('{"i":99}\n')
    with mock.patch.object(ml.subprocess, "run", side_effect=fake_run):
        rc, err, need = ml._validate_or_repair_corpora(td, ["light"], 5)
    assert rc == 0 and need == ["light"], (rc, err, need)

print("G8 resource guard regression test PASSED")
