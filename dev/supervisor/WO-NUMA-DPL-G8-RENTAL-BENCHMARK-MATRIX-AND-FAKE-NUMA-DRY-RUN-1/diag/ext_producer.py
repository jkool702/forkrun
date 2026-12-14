#!/usr/bin/env python3
"""ext_producer.py -- external-process pipe producer (Tier 1).

A standalone process writing deterministic records to stdout (a pipe
the consumer reads), at a controlled pace. Replaces in-process thread
producers for rental pipe cells: honest external producer, no
threaded-fork contamination of the consumer, and explicit rate/burst
control for slow-producer and backpressure tests.

Record format (default): W1 fixture lines `l%014d\n` (16 B) with a
monotonic index, so a consumer-side checker can verify exactness and
detect loss/reordering. --pattern repeat emits one fixed block.

Usage:
  ext_producer.py --records 200000 [--rate-bps 10000000] \
      [--burst-records 1000] [--delay-s 0.003] > pipe
--rate-bps 0 (default) = as fast as the pipe accepts.
--delay-s sleeps after each burst (deliberately slow producer).
A ready file (path in --ready-file) is written after the first burst
so a driver can timestamp first-byte latency against a known start.
"""
import argparse
import os
import sys
import time


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--records", type=int, required=True)
    ap.add_argument("--rec-bytes", type=int, default=16)
    ap.add_argument("--rate-bps", type=float, default=0.0,
                    help="target bytes/s; 0 = unpaced")
    ap.add_argument("--burst-records", type=int, default=4096)
    ap.add_argument("--delay-s", type=float, default=0.0,
                    help="sleep after each burst")
    ap.add_argument("--pattern", choices=["lines", "repeat"],
                    default="lines")
    ap.add_argument("--ready-file")
    args = ap.parse_args(argv)
    out = sys.stdout.buffer
    start = time.monotonic()
    written = 0
    ready_done = False
    # prebuild one burst template for repeat pattern
    blk = (b"l%014d\n" % 0)[:args.rec_bytes].ljust(args.rec_bytes, b"x")
    block = blk * args.burst_records
    while written < args.records:
        n = min(args.burst_records, args.records - written)
        if args.pattern == "lines":
            if args.rec_bytes == 16:
                chunk = b"".join(b"l%014d\n" % i
                                  for i in range(written, written + n))
            else:
                chunk = b"".join(
                    (b"r%014d" % i)[:args.rec_bytes].ljust(
                        args.rec_bytes, b"\n")[:args.rec_bytes]
                    for i in range(written, written + n))
        else:
            chunk = block[:n * args.rec_bytes]
        out.write(chunk)
        out.flush()
        written += n
        if not ready_done and args.ready_file:
            with open(args.ready_file, "w") as f:
                f.write(f"first_burst_done monotonic={time.monotonic()}\n")
            ready_done = True
        if args.delay_s:
            time.sleep(args.delay_s)
        if args.rate_bps > 0:
            # pace: sleep until the schedule says we may have written this much
            target = written * args.rec_bytes / args.rate_bps
            elapsed = time.monotonic() - start
            if target > elapsed:
                time.sleep(target - elapsed)
    out.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
