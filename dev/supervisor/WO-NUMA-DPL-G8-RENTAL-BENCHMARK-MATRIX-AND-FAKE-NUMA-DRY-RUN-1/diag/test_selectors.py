#!/usr/bin/env python3
"""Regression test: babysitter selectors vs runtime-targeted manifests.

Round-4 review finding: runtime-targeted sizing rewrites size_class
to t* buckets; size_class-keyed selectors then matched only histml
cells (core) and NOTHING (pipe). The runner also treated an empty
--cells selection as unfiltered. This test regenerates fixed-size
and runtime-targeted manifests, runs the tag-based selectors, and
asserts the runner fails closed on an empty/unmatched selection.
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
G8 = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(os.path.dirname(G8)))
GEN = os.path.join(G8, "gen_manifest.py")
RUNNER = os.path.join(G8, "run_g8_benchmarks.py")
RATES = os.path.join(G8, "fulldry_cell_rates.json")


def gen(args, out):
    subprocess.run([sys.executable, GEN, "--out", out] + args,
                   check=True, capture_output=True, text=True)
    return json.load(open(out))


def counts(m):
    cells = m["cells"]
    core = [c for c in cells if "phase-core" in c.get("tags", [])]
    pipe = [c for c in cells if "phase-pipe" in c.get("tags", [])]
    med = [c for c in cells if "phase-medium" in c.get("tags", [])]
    covered = {c["benchmark_id"] for c in cells
               if "phase-core" in c.get("tags", [])
               or "phase-pipe" in c.get("tags", [])
               or "phase-medium" in c.get("tags", [])
               or c["mode"] == "stage0"
               or c["benchmark_id"].startswith(("wscale-", "qsweep2-"))}
    orphans = [c["benchmark_id"] for c in cells
               if c["benchmark_id"] not in covered]
    return core, pipe, med, orphans


with tempfile.TemporaryDirectory() as td:
    fixed = gen(["--rental", "--cores", "128", "--phys-nodes", "2"],
                os.path.join(td, "fixed.json"))
    targeted = gen(["--rental", "--cores", "128", "--phys-nodes", "2",
                    "--runtime-target", "--rates", RATES],
                   os.path.join(td, "targeted.json"))
    for name, m in (("fixed", fixed), ("targeted", targeted)):
        core, pipe, med, orphans = counts(m)
        assert len(core) >= 100, (name, len(core))
        assert len(pipe) >= 30, (name, len(pipe))
        assert len(med) >= 40, (name, len(med))
        assert not orphans, (name, orphans[:5])
        # pipe must contain application-plugin cells, not only synth
        assert any("ml-light" in c["benchmark_id"] or "yyjson" in c["benchmark_id"]
                   for c in pipe), name
        print(f"{name}: cells={len(m['cells'])} core={len(core)} "
              f"pipe={len(pipe)} medium={len(med)} orphans=0")

    # Runner must fail closed on an unmatched explicit selection,
    # before generating fixtures / running anything.
    outdir = os.path.join(td, "should-not-run")
    r = subprocess.run(
        [sys.executable, RUNNER, "--manifest",
         os.path.join(td, "targeted.json"), "--outdir", outdir,
         "--section", "production", "--cells", "no-such-cell-xyz"],
        capture_output=True, text=True, timeout=120, cwd=REPO)
    assert r.returncode != 0, r.stdout[-500:]
    assert "selected no cells" in (r.stderr + r.stdout), \
        (r.stderr + r.stdout)[-800:]
    assert not os.path.exists(os.path.join(outdir, "runs.jsonl"))

    # And on an explicitly EMPTY selection (the pipe-selector failure mode).
    r = subprocess.run(
        [sys.executable, RUNNER, "--manifest",
         os.path.join(td, "targeted.json"), "--outdir",
         os.path.join(td, "should-not-run2"), "--section", "production",
         "--cells", ""],
        capture_output=True, text=True, timeout=120, cwd=REPO)
    assert r.returncode != 0 and "selected no cells" in (r.stderr + r.stdout), \
        (r.returncode, (r.stderr + r.stdout)[-500:])

print("selector regression test PASSED")
