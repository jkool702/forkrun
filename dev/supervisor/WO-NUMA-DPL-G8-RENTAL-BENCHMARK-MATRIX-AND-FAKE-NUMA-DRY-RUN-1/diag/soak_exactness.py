#!/usr/bin/env python3
"""soak_exactness.py -- randomized exactness soak (prep-2, long run).

Draws random configurations (map/stream x DPL/blind/zero-copy/
c_drain x orders x workers/nodes x corpus sizes x payloads), runs
them, and verifies output EXACTLY (byte-for-byte vs the expected
transform). This is the silent-tail-loss bug class (W-STREAMDRAIN):
failures print the full config + iteration seed so any hit is
reproducible. Intended to run for hours unattended before rental.

Usage: soak_exactness.py [--iterations N] [--seed S] [--log FILE]
Exit 0 = all exact. Exit 1 = at least one failure (details in log).
"""
import argparse
import os
import random
import sys
import tempfile
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "..", "..", "python"))
import forkrun  # noqa: E402

UPPER = lambda b: bytes(b.data).upper()  # noqa: E731
_REPO = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                     "..", "..", "..", "..")
SYNTH = "/tmp/opencode/ml_plugin_synth.so"


def _ensure_synth():
    if os.path.exists(SYNTH):
        return
    import subprocess
    src = os.path.join(_REPO, "python", "benchmarks", "ml", "plugins",
                       "ml_plugin_synth.c")
    subprocess.run(["gcc", "-O3", "-shared", "-fPIC", "-march=native",
                    "-I", os.path.join(_REPO, "ring_loadables"),
                    "-o", SYNTH, src, "-lm"], check=True)


def run_one(rng, it):
    nrec = rng.choice([500, 2000, 20000, 100000, 100000, 500000])
    rec = rng.choice([16, 128])
    if rec == 16:
        data = b"".join(b"l%014d\n" % i for i in range(nrec))
    else:
        data = b"".join(b'{"i":%d,"s":"%s"}\n' % (
            i, b"x" * max(0, 118 - len(str(i)))) for i in range(nrec))
    workers = rng.choice([1, 2, 4, 8, 16])
    use_stream = rng.random() < 0.4
    dpl = rng.random() < 0.6
    zc = dpl and rng.random() < 0.4
    cdrain = use_stream and rng.random() < 0.5
    order = rng.choice(["none", "index"]) if not cdrain else "none"
    # Node/blind validity (learned from the first 5000-iter run, where
    # 650/5000 draws were invalid combos, zero exactness failures):
    # - blind requires multi-node (ValueError on @1)
    # - stream+dpl mirrors the runner: nodes='@N' WITH dpl_nodes=''
    #   (omitting dpl_nodes routes v0 stream to the nodes='auto'/1 path)
    if dpl:
        nodes = rng.choice(["@2", "@4"] if use_stream
                           else ["@1", "@2", "@4"])
    elif use_stream:
        nodes = 1  # v0 stream supports nodes=1/auto only (int)
    else:
        nodes = rng.choice([1, "@2", "@4"])
    blind = dpl and nodes != "@1" and rng.random() < 0.4
    payload = rng.choice(["upper", "upper", "identity"]
                         + ([] if use_stream else ["synth"]))
    tmp = tempfile.mkdtemp(prefix="soak-")
    src = os.path.join(tmp, "in.bin")
    with open(src, "wb") as f:
        f.write(data)
    cfg = dict(it=it, nrec=nrec, rec=rec, workers=workers,
               stream=use_stream, dpl=dpl, blind=blind, zc=zc,
               c_drain=cdrain, order=order, nodes=nodes, payload=payload)
    try:
        if payload == "synth":
            if use_stream:
                return cfg, None, "skipped(stream has no plugin mode here)"
            out = forkrun.map(
                f"{SYNTH}:synth_memcpy", src, mode="plugin",
                workers=workers, nodes=nodes if not dpl else nodes,
                dpl=dpl, dpl_nodes='', dpl_zero_copy=zc, dpl_numa_blind=blind,
                order=order)
            got = b"".join(bytes(x) for x in out)
            want = data
        elif payload == "upper":
            want = data.upper()
            if use_stream:
                got = b"".join(bytes(x) for x in forkrun.stream(
                    UPPER, src, workers=workers, nodes=nodes, dpl=dpl,
                    dpl_nodes='', dpl_zero_copy=zc, dpl_numa_blind=blind,
                    c_drain=cdrain, order=order))
            else:
                out = forkrun.map(UPPER, src, workers=workers,
                                  nodes=nodes, dpl=dpl, dpl_nodes='', dpl_zero_copy=zc,
                                  dpl_numa_blind=blind, order=order)
                got = b"".join(bytes(x) for x in out)
        else:  # identity
            want = data
            if use_stream:
                got = b"".join(bytes(x) for x in forkrun.stream(
                    lambda b: bytes(b.data), src, workers=workers,
                    nodes=nodes, dpl=dpl, dpl_nodes='', dpl_zero_copy=zc,
                    dpl_numa_blind=blind, c_drain=cdrain, order=order))
            else:
                out = forkrun.map(lambda b: bytes(b.data), src,
                                  workers=workers, nodes=nodes, dpl=dpl,
                                  dpl_nodes='', dpl_zero_copy=zc, dpl_numa_blind=blind,
                                  order=order)
                got = b"".join(bytes(x) for x in out)
        # order="none" legitimately reorders: compare record multisets
        # (corpus records are single lines, no embedded newlines).
        ok = (got == want) if order == "index" else (
            len(got) == len(want)
            and sorted(got.split(b"\n")) == sorted(want.split(b"\n")))
        if ok:
            return cfg, True, ""
        return cfg, False, f"want {len(want)}B got {len(got)}B"
    except Exception as e:  # noqa: BLE001 - soak records, never dies on one iter
        return cfg, False, f"exception {type(e).__name__}: {e}"
    finally:
        try:
            os.unlink(src)
            os.rmdir(tmp)
        except OSError:
            pass


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--iterations", type=int, default=400)
    ap.add_argument("--seed", type=int, default=20261214)
    ap.add_argument("--log")
    args = ap.parse_args(argv)
    _ensure_synth()
    rng = random.Random(args.seed)
    logf = open(args.log, "a") if args.log else sys.stdout
    fails = 0
    t0 = time.time()
    for it in range(args.iterations):
        cfg, ok, msg = run_one(rng, it)
        if ok is False:
            fails += 1
            print(f"FAIL it={it} seed={args.seed} cfg={cfg} {msg}",
                  file=logf, flush=True)
        elif ok is None:
            print(f"SKIP it={it} {msg}", file=logf, flush=True)
        if (it + 1) % 25 == 0:
            print(f"soak {it+1}/{args.iterations} fails={fails} "
                  f"elapsed={time.time()-t0:.0f}s", file=logf, flush=True)
    print(f"SOAK DONE iterations={args.iterations} fails={fails} "
          f"elapsed={time.time()-t0:.0f}s seed={args.seed}", file=logf,
          flush=True)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
