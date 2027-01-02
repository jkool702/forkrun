#!/usr/bin/env python3
"""Regression test: perf_flamegraph preset selection + fold pipeline
(with fake perf/FlameGraph executables so no PMU or real perf is needed),
and pregenerate_fixtures tag selection."""
import gzip
import os
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
G8 = HERE.parent
sys.path.insert(0, str(G8))
sys.path.insert(0, str(HERE))
import gen_manifest as gm  # noqa: E402
import perf_flamegraph as pf  # noqa: E402
import pregenerate_fixtures as pg  # noqa: E402


def expected(phys, dpl, leg):
    return [
        f"wscale-pylocked-discard-dpl-n{dpl}-w192",
        f"wscale-pylocked-discard-dpl-blind-n{dpl}-w192",
        f"wscale-pylocked-discard-legacy-n{leg}-w192",
        f"wscale-pylocked-yyjson-dpl-n{dpl}-w192",
    ]


import json  # noqa: E402
_RATES = json.load(open(G8 / "fulldry_cell_rates.json"))
for phys, dpl, leg in [(2, 2, 2), (4, 4, 4), (2, 4, 2), (8, 8, 8)]:
    # Exercise the exact rental-shaped runtime-targeted manifest too:
    # size_class becomes t* buckets and must not affect preset selection.
    m = gm.build_rental(cores=192, phys_nodes=phys,
                        dpl_nodes=dpl, legacy_nodes=leg,
                        runtime_target=True, rates=_RATES,
                        rate_scale=1.0, target_s=5.0)
    got = [c["benchmark_id"] for _, c in
           pf.select_cells(m, 192, dpl, leg)]
    assert got == expected(phys, dpl, leg), (phys, dpl, leg, got)
print("preset selection (fixed + runtime-targeted) PASSED")

# pregenerate_fixtures tag/explicit selection
m = gm.build_rental(cores=192, phys_nodes=2)
sel = pg.select_cells(m, tags="phase-core,phase-pipe")
assert sel and all(("phase-core" in c.get("tags", []) or
                    "phase-pipe" in c.get("tags", [])) for c in sel)
assert len({c["benchmark_id"] for c in sel}) == len(sel)
one = pg.select_cells(m, explicit="wscale-pylocked-discard-dpl-n2-w192")
assert [c["benchmark_id"] for c in one] == [
    "wscale-pylocked-discard-dpl-n2-w192"]
print("fixture pregen selection PASSED")


def write_exec(path, text):
    path.write_text(text)
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP |
               stat.S_IXOTH)


with tempfile.TemporaryDirectory() as td:
    td = Path(td)
    fake_perf = td / "fake_perf.py"
    write_exec(fake_perf, f"""#!{sys.executable}
import sys
if len(sys.argv) > 1 and sys.argv[1] == "script":
    sys.stdout.write("python3;foo;bar 10\\npython3;baz 5\\n")
elif len(sys.argv) > 1 and sys.argv[1] == "report":
    sys.stdout.write("# fake perf report\\n")
else:
    sys.stderr.write("unexpected args %r\\n" % (sys.argv[1:],))
    sys.exit(2)
""")
    sc = td / "stackcollapse-perf.pl"
    write_exec(sc, "#!/bin/sh\ncat\n")
    fg = td / "flamegraph.pl"
    write_exec(fg, "#!/bin/sh\necho '<svg>fake</svg>'\n")

    class FakePerf:
        def simple(self, args):
            return [sys.executable, str(fake_perf)] + list(args)

    data = td / "perf.data"
    data.write_bytes(b"fake perf data")
    rep = td / "r0"
    out = pf.fold_perfdata(FakePerf(), data, rep, "stacks", sc)
    assert out["samples"] == 15, out
    assert out["report_ok"] and Path(out["folded_gz"]).is_file()
    assert Path(out["report"]).read_text().strip() == "# fake perf report"
    assert not (rep / ".stacks.perf.script").exists()
    with gzip.open(out["folded_gz"], "rt") as fh:
        assert "python3;foo;bar 10" in fh.read()
    # aggregate two folded files
    data2 = td / "perf2.data"
    data2.write_bytes(b"fake2")
    rep2 = td / "r1"
    out2 = pf.fold_perfdata(FakePerf(), data2, rep2, "stacks", sc)
    agg, n = pf.aggregate_folded([out["folded_gz"], out2["folded_gz"]],
                                 td / "agg.folded.gz")
    assert n == 30, n
    svg = pf.make_svg(agg, td / "x.svg", "test", fg)
    assert svg.read_text().strip() == "<svg>fake</svg>"
    assert not (td / ".x.svg.folded.tmp").exists()
print("fold/aggregate/flamegraph pipeline PASSED")
print("PERF FLAMEGRAPH TEST PASSED")
