#!/usr/bin/env python3
"""Pre-generate G8 manifest fixtures + hashes (untimed prefetch).

Designed to run in parallel with perf-flamegraph `--stage fold` (or
other non-measuring work) after perf capture is complete, so Phase 2
measurements start with all fixture files and hash sidecars ready.
It reuses run_g8_benchmarks.py's authoritative fixture generation/hash
functions and the same 40%-of-available-memory fixture budget guard; it
never runs a benchmark and never writes a runs.jsonl.

Usage:
  python3 $G8/diag/pregenerate_fixtures.py \
      --manifest $G8/BENCHMARK_MANIFEST_RENTAL.json \
      --tags phase-core,phase-pipe
  # or explicit cells:
  python3 $G8/diag/pregenerate_fixtures.py --manifest ... --cells id1,id2
"""
import argparse
import importlib.util
import json
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
G8 = HERE.parent
RUNNER_PATH = G8 / "run_g8_benchmarks.py"


def load_runner():
    spec = importlib.util.spec_from_file_location(
        "_g8_runner_fixture_pregen", str(RUNNER_PATH))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def select_cells(manifest, tags=None, explicit=None):
    cells = manifest.get("cells", [])
    byid = {c["benchmark_id"]: c for c in cells}
    if explicit:
        ids = [x.strip() for x in explicit.split(",") if x.strip()]
        missing = [x for x in ids if x not in byid]
        if missing:
            raise SystemExit(f"FATAL: unknown cell(s): {missing}")
        return [byid[x] for x in ids]
    wanted = [t.strip() for t in (tags or "").split(",") if t.strip()]
    if not wanted:
        raise SystemExit("FATAL: pass --tags or --cells")
    out = [c for c in cells
           if any(t in (c.get("tags") or []) for t in wanted)]
    if not out:
        raise SystemExit(f"FATAL: no cells match tags {wanted}")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--tags", default=None,
                    help="comma-separated manifest tags (e.g. "
                         "phase-core,phase-pipe)")
    ap.add_argument("--cells", default=None,
                    help="explicit comma-separated benchmark ids")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    manifest_path = Path(args.manifest).resolve()
    with open(manifest_path) as fh:
        manifest = json.load(fh)
    cells = select_cells(manifest, args.tags, args.cells)
    runner = load_runner()
    runner.SIZES = dict(manifest.get("sizes", {}))
    target_s = ((manifest.get("rental") or {})
                .get("runtime_targeted") or {}).get("target_s")
    chk = runner._rg.check_fixture_memory(cells, target_s=target_s)
    print(f"[pregen] cells={len(cells)} fixture_live_gib="
          f"{chk.get('live_gib')} available_gib={chk.get('available_gib')} "
          f"limit_gib={chk.get('limit_gib')} ok={chk.get('ok')}", flush=True)
    if not chk.get("ok"):
        print("FATAL: " + chk.get("message", "fixture budget check failed"),
              file=sys.stderr)
        return 2
    # Mirror runner's non-tmpfs placement preflight.
    for placement in sorted({c.get("input_placement", "tmpfs")
                             for c in cells}):
        if placement == "tmpfs":
            continue
        pcells = [c for c in cells
                  if c.get("input_placement", "tmpfs") == placement]
        pdir = runner.FIXDIRS[placement]
        dchk = runner._rg.check_fixture_disk(pdir, pcells)
        if not dchk.get("ok"):
            print("FATAL: " + dchk.get("message", "fixture disk check failed"),
                  file=sys.stderr)
            return 2
    if args.dry_run:
        combos = sorted({(c["workload"], c["size_class"]) for c in cells})
        for w, sz in combos:
            print(f"[pregen] would generate {w}-{sz}", flush=True)
        return 0
    combos = sorted({(c["workload"], c["size_class"]) for c in cells})
    print(f"[pregen] generating {len(combos)} fixture combos under "
          f"{runner.FIXDIR}", flush=True)
    for w, sz in combos:
        try:
            path = runner.fixture_path(w, sz)
            q = path if isinstance(path, (str, os.PathLike)) else str(path)
            size = os.path.getsize(q)
            if size != runner.SIZES[sz]:
                raise RuntimeError(f"{q}: size {size} != {runner.SIZES[sz]}")
            ih, uh = runner.fixture_hashes(w, sz)
            print(f"[pregen] {w}-{sz} {size}B -> {q} hash={ih[:16]}…",
                  flush=True)
        except Exception as e:  # noqa: BLE001
            print(f"FATAL: pregen {w}-{sz} failed: {e}", file=sys.stderr)
            return 2
    # Non-tmpfs (block) placements duplicate fixtures into their own dir.
    for placement in sorted({c.get("input_placement", "tmpfs")
                             for c in cells}):
        if placement == "tmpfs":
            continue
        pdir = runner.FIXDIRS[placement]
        pcombos = sorted({(c["workload"], c["size_class"]) for c in cells
                          if c.get("input_placement", "tmpfs") == placement})
        for w, sz in pcombos:
            try:
                p = runner.fixture_path(w, sz, pdir)
                print(f"[pregen] {placement} {w}-{sz} -> {p}", flush=True)
            except Exception as e:  # noqa: BLE001
                print(f"FATAL: pregen[{placement}] {w}-{sz} failed: {e}",
                      file=sys.stderr)
                return 2
    print("[pregen] complete", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
