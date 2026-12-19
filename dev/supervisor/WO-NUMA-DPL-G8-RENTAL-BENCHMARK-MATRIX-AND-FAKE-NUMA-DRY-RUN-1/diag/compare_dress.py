#!/usr/bin/env python3
"""compare_dress.py -- dress2 rerun vs Dec-14 baseline delta report.

Per-cell: median MB/s both runs, delta %, MAD overlap flag, integrity
counts, and ZC rung attestation shifts. Cells only in one run are
listed separately (manifest drift). Flags: |delta|>10% with
non-overlapping MAD bands = SIGNAL; else noise-consistent.
"""
import json
import statistics
import sys
from collections import defaultdict


def load(path):
    by = defaultdict(list)
    integ = defaultdict(int)
    rungs = defaultdict(lambda: defaultdict(int))
    for line in open(path):
        r = json.loads(line)
        if r.get("warmup_or_measured") != "measured":
            continue
        cid = r["benchmark_id"]
        if r.get("bytes_per_second"):
            by[cid].append(r["bytes_per_second"] / 1e6)
        if not r.get("integrity_status"):
            integ[cid] += 1
        rep = (r.get("evidence") or {}).get("dpl_report") or {}
        if rep.get("transfer"):
            rungs[cid][rep["transfer"]] += 1
    return by, integ, rungs


def stats(vals):
    med = statistics.median(vals)
    mad = statistics.median([abs(v - med) for v in vals])
    return med, mad


def main():
    base_p, new_p = sys.argv[1], sys.argv[2]
    b_all, b_int, b_rung = load(base_p)
    n_all, n_int, n_rung = load(new_p)
    print(f"baseline cells={len(b_all)} new cells={len(n_all)}")
    print(f"added in new: {sorted(set(n_all)-set(b_all))}")
    print(f"only in baseline: {sorted(set(b_all)-set(n_all))}")
    print(f"integrity failures: baseline={sum(b_int.values())} new={sum(n_int.values())}")
    rows = []
    for cid in sorted(set(b_all) & set(n_all)):
        bm, bmad = stats(b_all[cid])
        nm, nmad = stats(n_all[cid])
        d = (nm - bm) / bm * 100 if bm else 0
        overlap = not (nm + nmad < bm - bmad or bm + bmad < nm - nmad)
        rows.append((cid, bm, nm, d, overlap, len(b_all[cid]), len(n_all[cid])))
    sig = [r for r in rows if abs(r[3]) > 10 and not r[4]]
    print(f"\nSIGNAL cells (|delta|>10%, MAD bands disjoint): {len(sig)}")
    for cid, bm, nm, d, ov, bn, nn in sorted(sig, key=lambda r: -abs(r[3])):
        print(f"  {cid}: {bm:.0f} -> {nm:.0f} MB/s ({d:+.1f}%, n={bn}/{nn})")
    big = [r for r in rows if abs(r[3]) > 10]
    print(f"\ncells |delta|>10% (incl. overlapping): {len(big)}")
    for cid, bm, nm, d, ov, bn, nn in sorted(big, key=lambda r: -abs(r[3]))[:15]:
        print(f"  {cid}: {bm:.0f} -> {nm:.0f} ({d:+.1f}%, overlap={ov})")
    import statistics as st
    ds = [r[3] for r in rows]
    print(f"\nmedian delta {st.median(ds):+.2f}%  p10 {sorted(ds)[len(ds)//10]:+.1f}%  "
          f"p90 {sorted(ds)[9*len(ds)//10]:+.1f}%  n_cells={len(rows)}")
    # rung shifts
    print("\nrung attestation shifts:")
    for cid in sorted(set(b_rung) | set(n_rung)):
        b, n = dict(b_rung.get(cid, {})), dict(n_rung.get(cid, {}))
        if b != n:
            print(f"  {cid}: {b} -> {n}")


if __name__ == "__main__":
    main()
