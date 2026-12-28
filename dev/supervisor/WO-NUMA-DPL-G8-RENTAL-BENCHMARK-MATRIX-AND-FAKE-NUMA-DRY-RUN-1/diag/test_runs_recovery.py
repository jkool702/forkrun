#!/usr/bin/env python3
"""Regression test: runs.jsonl recovery must never lose a record
that the in-memory done-set believes is complete.

Round-8 review P1: the first recovery implementation summed valid
line lengths and truncated there — with corruption mid-file, the
truncate cut into a valid trailing record while the done-set
retained it, silently losing persisted evidence. These cases pin
the offset-tracked contract: tail corruption truncates at the
first bad offset; mid-file corruption rewrites with valid records
preserved; a newline-less valid tail gets separated.
"""
import importlib.util
import json
import os
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "runner", os.path.join(HERE, "..", "run_g8_benchmarks.py"))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


def rec(cid, rep, ok=True):
    return json.dumps({"benchmark_id": cid,
                       "warmup_or_measured": "measured",
                       "repetition": rep, "integrity_status": ok}).encode()


def write(path, chunks):
    with open(path, "wb") as f:
        for c in chunks:
            f.write(c if c.endswith(b"\n") or c == b"" else c + b"\n")


def load(path):
    return mod._load_runs_summary(path)


def disk_ids(path):
    out = []
    for line in open(path, "rb"):
        if line.strip():
            out.append(json.loads(line)["repetition"])
    return out


with tempfile.TemporaryDirectory() as td:
    # Case 1: tail corruption -> truncate at first bad offset.
    p = os.path.join(td, "tail.jsonl")
    write(p, [rec("a", 1), rec("a", 2), b'{"benchmark_id": "a", "rep'])
    s = load(p)
    assert [r["repetition"] for r in s["a"]] == [1, 2], s
    assert disk_ids(p) == [1, 2], disk_ids(p)
    # append after recovery stays parseable
    with open(p, "ab") as f:
        f.write(rec("a", 3) + b"\n")
    assert disk_ids(p) == [1, 2, 3]

    # Case 2: MID-FILE corruption with valid record after it.
    # (The round-8 P1 scenario: old length-sum truncate destroyed
    # record 3's tail while the done-set kept it.)
    p = os.path.join(td, "mid.jsonl")
    write(p, [rec("a", 1), b"corrupt!!!", rec("a", 3)])
    s = load(p)
    assert [r["repetition"] for r in s["a"]] == [1, 3], s
    assert disk_ids(p) == [1, 3], disk_ids(p)  # B preserved on disk too

    # Case 3: valid final line without newline -> separated.
    p = os.path.join(td, "nonl.jsonl")
    with open(p, "wb") as f:
        f.write(rec("a", 1) + b"\n" + rec("a", 2))  # no trailing \n
    s = load(p)
    assert [r["repetition"] for r in s["a"]] == [1, 2]
    with open(p, "ab") as f:
        f.write(rec("a", 3) + b"\n")
    assert disk_ids(p) == [1, 2, 3], disk_ids(p)

    # Case 4: clean file untouched.
    p = os.path.join(td, "clean.jsonl")
    write(p, [rec("a", 1), rec("a", 2)])
    before = open(p, "rb").read()
    s = load(p)
    assert open(p, "rb").read() == before
    assert len(s["a"]) == 2

print("runs.jsonl recovery regression test PASSED")
