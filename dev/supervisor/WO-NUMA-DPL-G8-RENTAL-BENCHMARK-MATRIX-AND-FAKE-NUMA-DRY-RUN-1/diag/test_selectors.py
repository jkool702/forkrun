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
    # This test pins selector membership, not host RAM. Provide a large
    # synthetic available-memory budget so the manifest generator's new
    # fixture live-set budget gate does not depend on the runner host
    # (the gate itself is covered by diag/test_resource_guards.py).
    harness = (
        "import sys, os\n"
        "G8 = sys.argv[1]\n"
        "sys.path.insert(0, G8)\n"
        "import resource_guard as rg\n"
        "rg.available_memory_bytes = lambda: {"
        "'available_bytes': 1 << 50, 'available_gib': 1024.0, "
        "'available_source': 'test-override'}\n"
        "import gen_manifest\n"
        "sys.argv = [os.path.join(G8, 'gen_manifest.py')] + sys.argv[2:]\n"
        "gen_manifest.main()\n"
    )
    subprocess.run([sys.executable, "-c", harness, G8, "--out", out] + args,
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
    # Exact-count pins (round-5 review fix: the previous >= floors let
    # substantial selector drift pass). When the manifest intentionally
    # gains cells, update these numbers in the same commit.
    EXPECTED = {"core": 119, "pipe": 48, "medium": 54}  # pipe excludes 2 pread_only cells (pread rejected on pipe input)
    phase_sets = {}
    for name, m in (("fixed", fixed), ("targeted", targeted)):
        core, pipe, med, orphans = counts(m)
        assert len(core) == EXPECTED["core"], (name, len(core))
        assert len(pipe) == EXPECTED["pipe"], (name, len(pipe))
        assert len(med) == EXPECTED["medium"], (name, len(med))
        assert not orphans, (name, orphans[:5])
        # pipe must contain application-plugin cells, not only synth
        assert any("ml-light" in c["benchmark_id"] or "yyjson" in c["benchmark_id"]
                   for c in pipe), name
        # pipe matrix is a Phase-2 subset re-run on pipe input
        assert {c["benchmark_id"] for c in pipe} <= \
            {c["benchmark_id"] for c in core}, name
        phase_sets[name] = {
            "core": {c["benchmark_id"] for c in core},
            "pipe": {c["benchmark_id"] for c in pipe},
            "medium": {c["benchmark_id"] for c in med},
        }
        print(f"{name}: cells={len(m['cells'])} core={len(core)} "
              f"pipe={len(pipe)} medium={len(med)} orphans=0")
    # The guarantee in the docstring: identical phase membership
    # between fixed-size and runtime-targeted manifests (size_class
    # bucketing must not change selection).
    for phase in ("core", "pipe", "medium"):
        assert phase_sets["fixed"][phase] == phase_sets["targeted"][phase], \
            (phase, phase_sets["fixed"][phase] ^ phase_sets["targeted"][phase])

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
