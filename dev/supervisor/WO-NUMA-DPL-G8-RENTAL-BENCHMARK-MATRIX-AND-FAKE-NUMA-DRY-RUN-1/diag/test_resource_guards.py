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

# Quota visibility is advisory metadata, not part of the hard gate:
# an abundant filesystem with a restrictive reported quota still passes
# preflight, with explicit quota_enforced=false/policy recorded (actual
# write EDQUOT aborts the batch instead of being silently accepted).
with mock.patch.object(rg, "disk_stats", return_value=big_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": True,
                                        "raw": "space quota 1K limit 1K",
                                        "reason": None}):
    _qa = rg.check_scratch("/tmp/out", cells)
assert _qa["ok"], _qa
assert _qa["quota_enforced"] is False, _qa
assert _qa["quota_policy"] == "advisory_best_effort_only", _qa
assert "EDQUOT" in _qa["quota_note"], _qa
assert _qa["quota"]["discoverable"] is True, _qa
with mock.patch.object(rg, "disk_stats", return_value=fake_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": True,
                                        "raw": "space quota 1K limit 1K",
                                        "reason": None}):
    _qb = rg.check_scratch("/tmp/out", cells)
assert not _qb["ok"] and _qb["quota_enforced"] is False, _qb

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
# thp_writable must require BOTH sysfs knobs writable.
with mock.patch.object(rg, "_read_raw", return_value="[always]"), \
        mock.patch.object(rg.os, "access",
                          side_effect=lambda p, m: p.endswith("/enabled")):
    _st = rg.thp_state()
    assert _st["thp_enabled_writable"] is True, _st
    assert _st["thp_shmem_writable"] is False, _st
    assert _st["thp_writable"] is False, _st
with mock.patch.object(rg, "_read_raw", return_value="[always]"), \
        mock.patch.object(rg.os, "access", side_effect=lambda p, m: True):
    _st = rg.thp_state()
    assert _st["thp_writable"] is True, _st

# --- cgroup hierarchy: walk ALL ancestors, pick tightest available ---
with tempfile.TemporaryDirectory() as td:
    for sub in ("", "a", "a/b"):
        os.makedirs(os.path.join(td, sub), exist_ok=True)

    def _cg_write(sub, limit, usage):
        d = os.path.join(td, sub)
        with open(os.path.join(d, "memory.max"), "w") as fh:
            fh.write(str(limit))
        with open(os.path.join(d, "memory.current"), "w") as fh:
            fh.write(str(usage))

    _cg_write("", 10_000_000_000, 2_000_000_000)       # avail 8e9
    _cg_write("a", 6_000_000_000, 1_000_000_000)       # avail 5e9
    _cg_write("a/b", 4_000_000_000, 3_000_000_000)     # avail 1e9
    _cands = rg._cgroup_candidates(proc_cgroup_text="0::/a/b\n",
                                   mounts_text="", mount_root=td)
    _paths = [m for m, _c in _cands]
    assert os.path.join(td, "a/b", "memory.max") in _paths, _paths
    assert os.path.join(td, "a", "memory.max") in _paths, _paths
    assert os.path.join(td, "memory.max") in _paths, _paths
    _lim, _cur, _path = rg.cgroup_memory(_cands)
    assert _lim == 4_000_000_000 and _cur == 3_000_000_000, (_lim, _cur)
    assert _path.endswith("a/b/memory.max"), _path
    # Remove deepest finite limit; the intermediate ancestor must bind.
    with open(os.path.join(td, "a/b", "memory.max"), "w") as fh:
        fh.write("max")
    _lim, _cur, _path = rg.cgroup_memory(_cands)
    assert _lim == 6_000_000_000 and _cur == 1_000_000_000, (_lim, _cur)
    assert _path.endswith("a/memory.max"), _path
    # v1 hierarchy ancestors.
    for sub in ("memory", "memory/x", "memory/x/y"):
        os.makedirs(os.path.join(td, sub), exist_ok=True)
    for sub, lim, cur in (("memory", 9_000_000_000, 1_000_000_000),
                          ("memory/x", 5_000_000_000, 4_500_000_000)):
        with open(os.path.join(td, sub, "memory.limit_in_bytes"), "w") as fh:
            fh.write(str(lim))
        with open(os.path.join(td, sub, "memory.usage_in_bytes"), "w") as fh:
            fh.write(str(cur))
    _vcands = rg._cgroup_candidates(
        proc_cgroup_text="5:memory:/x/y\n",
        mounts_text=f"cgroup {td}/memory cgroup rw,memory 0 0\n")
    _vlim, _vcur, _vpath = rg.cgroup_memory(_vcands)
    assert _vlim == 5_000_000_000 and _vcur == 4_500_000_000, (
        _vlim, _vcur, _vpath)
    assert _vpath.endswith("memory/x/memory.limit_in_bytes"), _vpath

# --- set_mempolicy probe: nodemask sizing + allowed-node selection ---
assert rg.parse_node_list("0-3,8,10-12") == {0, 1, 2, 3, 8, 10, 11, 12}
_w0, _m0 = rg.build_nodemask_words([0])
assert _w0 == [1] and _m0 == 64, (_w0, _m0)
_w64, _m64 = rg.build_nodemask_words([64])
assert _w64 == [0, 1] and _m64 == 128, (_w64, _m64)
_wsp, _msp = rg.build_nodemask_words([1, 70, 130])
assert _wsp == [2, 64, 4], _wsp
assert _msp % 64 == 0 and _msp >= 131, _msp
assert rg.select_mempolicy_probe_node(
    online={0, 1, 2, 3}, allowed={2, 3}, has_memory={0, 1, 3}) == 3
assert rg.select_mempolicy_probe_node(
    online={0, 1, 2, 3}, allowed={2}, has_memory={0, 1}) is None
assert rg.select_mempolicy_probe_node(
    online={0, 2}, allowed=None, has_memory={2}) == 2
with tempfile.TemporaryDirectory() as td:
    ndir = os.path.join(td, "devices/system/node")
    os.makedirs(ndir)
    with open(os.path.join(ndir, "online"), "w") as fh:
        fh.write("0-3\n")
    with open(os.path.join(ndir, "has_memory"), "w") as fh:
        fh.write("0,2\n")
    _res = rg.probe_set_mempolicy(sysfs_root=td, allowed_nodes={1, 3})
    assert _res["status"] == "no_allowed_node", _res
# Fallback memory-node discovery via nodeN/meminfo when has_memory absent.
with tempfile.TemporaryDirectory() as td:
    ndir = os.path.join(td, "devices/system/node")
    os.makedirs(os.path.join(ndir, "node0"))
    os.makedirs(os.path.join(ndir, "node1"))
    with open(os.path.join(ndir, "node0/meminfo"), "w") as fh:
        fh.write("Node 0 MemTotal:       1024 kB\n")
    with open(os.path.join(ndir, "node1/meminfo"), "w") as fh:
        fh.write("Node 1 MemTotal:          0 kB\n")
    assert rg._node_has_memory(td) == {0}
_on, _allow, _hm = rg._probe_fields()
_exp_node = rg.select_mempolicy_probe_node(_on, _allow, _hm)
_probe = rg.probe_set_mempolicy()
if _exp_node is not None:
    assert _probe["status"] != "no_allowed_node", _probe
if _probe["status"] == "ok":
    assert _probe["node"] == _exp_node, (_probe, _exp_node)
    assert _probe["maxnode"] % 64 == 0, _probe
    assert _probe["nodemask_words"] == _probe["maxnode"] // 64, _probe
else:
    # CI seccomp may deny set_mempolicy; that is eperm, not malformed mask.
    assert _probe["status"] in ("eperm", "unsupported", "error"), _probe

# --- ML corpus directory storage preflight ---
_mlcells = [
    {"mode": "mlbench", "ml_variants": "light,medium"},
    {"mode": "mlbench", "ml_variants": "light"},
]
with mock.patch.object(rg, "disk_stats", return_value=fake_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": False,
                                        "reason": "units"}):
    _mlbad = rg.check_ml_corpus_disk("/tmp/ml-corpus-dir", _mlcells)
assert not _mlbad["ok"], _mlbad
assert _mlbad["variants"] == ["light", "medium"], _mlbad
assert "ml_corpus budget insufficient" in _mlbad["message"], _mlbad
assert _mlbad["additional_bytes"] == sum(
    rg.ML_VARIANT_BYTES_PER_RECORD[v] * rg.ML_BENCH_RECORDS
    for v in ("light", "medium")), _mlbad
with mock.patch.object(rg, "disk_stats", return_value=big_fs), \
        mock.patch.object(rg, "quota_best_effort",
                          return_value={"discoverable": False,
                                        "reason": "units"}):
    _mlok = rg.check_ml_corpus_disk("/tmp/ml-corpus-dir", _mlcells)
assert _mlok["ok"], _mlok
# Existing files count toward the budget.
with tempfile.TemporaryDirectory() as td:
    for v in ("light", "medium"):
        p = os.path.join(td, f"ml_{v}.jsonl")
        with open(p, "wb") as fh:
            fh.truncate(rg.ML_VARIANT_BYTES_PER_RECORD[v]
                        * rg.ML_BENCH_RECORDS)
    with mock.patch.object(rg, "disk_stats", return_value=big_fs), \
            mock.patch.object(rg, "quota_best_effort",
                              return_value={"discoverable": False,
                                            "reason": "units"}):
        _mlexist = rg.check_ml_corpus_disk(td, _mlcells)
    assert _mlexist["ok"] and _mlexist["additional_bytes"] == 0, _mlexist
try:
    rg.ml_corpus_variants([{"mode": "mlbench",
                            "ml_variants": "unknown"}])
    raise AssertionError("unknown ML variant accepted")
except ValueError:
    pass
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
    assert "starttime" in snap and "threads" in snap, snap
    assert "timeout_pidfd_pinned" in ev, ev
    if hasattr(os, "pidfd_open") and snap.get("starttime") is not None:
        assert snap["pid"] in ev["timeout_pidfd_pinned"], ev
finally:
    try:
        os.unlink(err_path)
    except OSError:
        pass

# Timeout cleanup must kill lingering descendants via pinned identity.
import signal as _signal  # noqa: E402
import time as _time  # noqa: E402
with tempfile.TemporaryDirectory() as td:
    _pidf = os.path.join(td, "child.pid")
    _errf = os.path.join(td, "stderr.log")
    _script = (
        "import os,time\n"
        f"fd=os.open({_pidf!r}, os.O_WRONLY|os.O_CREAT|os.O_TRUNC, 0o600)\n"
        "pid=os.fork()\n"
        "if pid==0:\n"
        "    os.write(fd, str(os.getpid()).encode()); os.close(fd)\n"
        "    time.sleep(60); os._exit(0)\n"
        "os.close(fd)\n"
        "time.sleep(60)\n"
    )
    with open(_errf, "wb") as _ef:
        _rc, _ev, _ = runner._run_timed(
            [sys.executable, "-c", _script], dict(os.environ), 0.8, _ef)
    _child = int(open(_pidf).read())
    try:
        assert _child in _ev.get("killed_leaked_descendants", []), _ev
        for _ in range(100):
            if not os.path.exists(f"/proc/{_child}"):
                break
            try:
                _st = open(f"/proc/{_child}/stat").read().rsplit(
                    ") ", 1)[-1].split()[0]
            except OSError:
                break
            if _st == "Z":
                break
            _time.sleep(0.02)
        else:
            raise AssertionError(f"descendant {_child} still alive after timeout")
    finally:
        try:
            os.kill(_child, _signal.SIGKILL)
        except OSError:
            pass

# Caller-side identity check: mismatched starttime never gates a kill.
_p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])
try:
    _st = runner._read_proc_starttime(_p.pid)
    assert _st is not None
    assert runner._signal_pinned_process(
        _p.pid, _st + 1, None, _signal.SIGKILL) is False
    assert _p.poll() is None
    _fd = runner._pin_pidfd(_p.pid, _st)
    if hasattr(os, "pidfd_open"):
        assert _fd is not None
    assert runner._signal_pinned_process(
        _p.pid, _st, _fd, _signal.SIGKILL) is True
    if _fd is not None:
        os.close(_fd)
    _p.wait(timeout=5)
finally:
    if _p.poll() is None:
        _p.kill()
        _p.wait()

# Runner ML-corpus preflight refuses before creating outdir.
_mlman = {
    "sizes": {"p2g": 2 ** 31},
    "source_commit": "test", "stage0_source_commit": "test",
    "cells": [{
        "benchmark_id": "ml-c1", "mode": "mlbench",
        "frontend": "python-locked", "workload": "ML-LIGHT",
        "size_class": "p2g", "input_bytes": 2 ** 31,
        "workers": 28, "global_nodes": 1, "selected_nodes": [0],
        "q_bytes": None, "warmup": 1, "reps": 1, "timeout_s": 10,
        "validation": "self-consistent:rc0", "payload_kind": "plugin",
        "placement": "aware", "tags": [],
        "ml_variants": "light,medium",
    }],
}
with tempfile.TemporaryDirectory() as td:
    _mp = os.path.join(td, "mlman.json")
    with open(_mp, "w") as fh:
        json.dump(_mlman, fh)
    _outdir = os.path.join(td, "should-not-exist")
    _mltmp = os.path.join(td, "ml-corpus")
    def _fake_disk(path, _mltmp=_mltmp, _big=big_fs, _low=fake_fs):
        if os.path.abspath(str(path)).startswith(os.path.abspath(_mltmp)):
            return _low
        return _big
    _argv = ["run_g8_benchmarks.py", "--manifest", _mp, "--outdir",
             _outdir, "--section", "production", "--cells", "ml-c1"]
    with mock.patch.object(sys, "argv", _argv), \
            mock.patch.dict(os.environ, {"G8_MLBENCH_TMPDIR": _mltmp}), \
            mock.patch.object(runner._rg, "disk_stats",
                              side_effect=_fake_disk), \
            mock.patch.object(runner._rg, "quota_best_effort",
                              return_value={"discoverable": False,
                                            "reason": "units"}), \
            mock.patch.object(runner, "_runner_fd_preflight",
                              return_value={"ok": True, "required": 1}), \
            mock.patch.object(runner._rg, "thp_state",
                              return_value={"ok": True,
                                            "thp_effective": "always",
                                            "thp_shmem_effective": "always",
                                            "thp_expected": None,
                                            "thp_match": None,
                                            "thp_writable": False}):
        try:
            runner.main()
            raise AssertionError("runner accepted low ML corpus storage")
        except SystemExit as e:
            assert "ml_corpus budget insufficient" in str(e), str(e)
    assert not os.path.exists(_outdir), "outdir created despite ML gate"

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
