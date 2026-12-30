#!/usr/bin/env python3
"""Summarize WO3 Phase B admission-window instrumentation from raw.jsonl."""
import json
import statistics
import sys


def med(vals):
    return statistics.median(vals) if vals else 0.0


def main(path="raw.jsonl"):
    rows = [json.loads(l) for l in open(path) if l.strip()]
    cases = []
    for r in rows:
        if r.get("case") and r["case"] not in cases:
            cases.append(r["case"])
    print("| case | exec/shard | W | elapsed ms | attempts | immediate % | after-wait | cv waits (timeouts) | cv wait avg/exec ms | mutex wait avg/exec ms | mutex hold avg/exec ms | admission avg/exec ms | admission % elapsed |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for cn in cases:
        rs = [r for r in rows if r.get("case") == cn and r.get("arm") == "inst_on"
              and r.get("ok") and r.get("verified")]
        if not rs:
            continue
        stats = [r["report_extra"]["admission_window_stats"] for r in rs]
        tots = [s["totals"] for s in stats]
        ex = stats[0]["executor_count"]
        sh = stats[0]["shard_count"]
        W = stats[0]["effective_admission_window_size"]
        el = med([r["elapsed_ns"] for r in rs])
        att = med([t["attempts"] for t in tots])
        imm = med([t["immediate_proceed"] for t in tots])
        paw = med([t["proceed_after_wait"] for t in tots])
        cvw = med([t["cv_waits"] for t in tots])
        cvt = med([t["cv_timeouts"] for t in tots])
        mw = med([t["mutex_wait_ns"] for t in tots]) / ex / 1e6
        mh = med([t["mutex_hold_ns"] for t in tots]) / ex / 1e6
        cvns = med([t["cv_wait_ns"] for t in tots]) / ex / 1e6
        adm = mw + mh
        pct = (adm * 1e6 / el * 100.0) if el else 0.0
        print(f"| {cn} | {ex}/{sh} | {W} | {el/1e6:.1f} | {att:.0f} | "
              f"{(imm/att*100) if att else 0:.1f}% | {paw:.0f} | "
              f"{cvw:.0f} ({cvt:.0f}) | {cvns:.2f} | {mw:.3f} | {mh:.3f} | "
              f"{adm:.3f} | {pct:.4f}% |")


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "raw.jsonl")
