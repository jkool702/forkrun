#!/usr/bin/env python3
"""G7D fake-NUMA production qualification matrix.

Runs production-artifact DPL cells on this host's fake-NUMA topology
(whatever it currently is; recorded in the result). No physical-NUMA
claims: fake nodes share all CPUs with uniform distances (see report).

Each case: exact output compare + exit 0. Recovery cases additionally
assert exactly one replacement via the production pidfile hooks.
Ownership-trace cases use the g6 test build (labelled test-build).
"""
import argparse
import json
import os
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)


def gen_inputs(wd):
    inputs = {
        "empty": b"",
        "one": b"hello\n",
        "exactq": b"a" * 4095 + b"\n",
        "qplus1": b"b" * 4096 + b"\nend\n",
        "partial": b"x" * 5000 + b"\n",
        "small": b"".join(b"line-%07d\n" % i for i in range(3000)),
    }
    paths = {}
    for name, data in inputs.items():
        p = os.path.join(wd, f"in-{name}.txt")
        open(p, "wb").write(data)
        paths[name] = p
    large = os.path.join(wd, "in-large.txt")
    if not os.path.exists(large):
        with open(large, "wb") as f:
            nlines = 49152000 // 16
            for i in range(0, nlines, 65536):
                f.write(b"".join(b"l%014d\n" % n
                                 for n in range(i, min(i + 65536, nlines))))
    paths["large"] = large
    huge = os.path.join(wd, "in-huge.txt")
    if not os.path.exists(huge):
        with open(huge, "wb") as f:
            nlines = 204800000 // 16
            for i in range(0, nlines, 65536):
                f.write(b"".join(b"l%014d\n" % n
                                 for n in range(i, min(i + 65536, nlines))))
    paths["huge"] = huge
    return paths


def bash_case(name, inp, expected, wd, nodes="@4", dpl_nodes="0,1,2,3",
              frun=None, kill=False, env_extra=None):
    frun = frun or os.path.join(REPO, "frun.bash")
    out = os.path.join(wd, f"{name}.out")
    err = os.path.join(wd, f"{name}.err")
    pidf = os.path.join(wd, f"{name}.pid")
    env = dict(os.environ)
    env.update({
        "FORKRUN_NUMA_INGEST": "distributed-pwrite-lazy",
        "FORKRUN_NUMA_INGEST_NODES": dpl_nodes,
        "FORKRUN_NUMA_INGEST_CLAIM": "4096",
    })
    if env_extra:
        env.update(env_extra)
    _extra = ("FORKRUN_NUMA_INGEST FORKRUN_NUMA_INGEST_NODES "
              "FORKRUN_NUMA_INGEST_CLAIM FORKRUN_TEST_INGEST_PIDFILE")
    if env_extra and "FR_DIST_TEST_ADMISSION_TRACE" in env_extra:
        _extra += " FR_DIST_TEST_ADMISSION_TRACE"
    cmd = (f"source {frun}; "
           f"FORKRUN_EXTRA_VARS='{_extra}' "
           f"FORKRUN_TEST_INGEST_PIDFILE={pidf} "
           f"frun --nodes={nodes} -k -l 100 printf '%s\\n' < {inp}")
    rec = {"case": name}
    with open(out, "wb") as so, open(err, "wb") as se:
        proc = subprocess.Popen(["timeout", "-s", "KILL", "300", "bash", "-c", cmd],
                                env=env, stdout=so, stderr=se, cwd=wd)
        if kill:
            victim = None
            t0 = time.time()
            while time.time() - t0 < 30:
                try:
                    ls = open(pidf).read().split()
                    if ls:
                        victim = int(ls[0])
                        break
                except Exception:
                    pass
                time.sleep(0.001)
            rec["victim"] = victim
            if victim:
                # let the entry attest + publish before killing (pidfile
                # is written at fork, before attestation lands)
                time.sleep(0.3)
                try:
                    os.kill(victim, signal.SIGSTOP)
                    time.sleep(0.05)
                    os.kill(victim, signal.SIGKILL)
                except ProcessLookupError:
                    rec["victim_already_exited"] = True
        rec["rc"] = proc.wait(timeout=320)
    got = open(out, "rb").read() if os.path.exists(out) else b""
    rec["exact"] = got == expected
    rec["bytes"] = len(got)
    if kill:
        try:
            rec["pidfile"] = [int(x) for x in open(pidf).read().split()]
        except Exception:
            rec["pidfile"] = []
        rec["exactly_one_replacement"] = len(rec["pidfile"]) == 2
    rec["pass"] = rec["rc"] == 0 and rec["exact"] and \
        (not kill or rec.get("exactly_one_replacement"))
    return rec


PY_DRIVER = '''\
import sys
sys.path.insert(0, %(repo)r + "/python")
import forkrun
def _upper(b):
    return bytes(b.data).upper()
mode = %(mode)r
src = %(src)r
if mode == "map":
    out = forkrun.map(_upper, src, nodes=%(nodes)r, workers=%(workers)d,
                      dpl=%(dpl)r, dpl_nodes=%(dpl_nodes)r, dpl_q="4096",
                      order="index")
    data = b"".join(bytes(x) for x in out)
else:
    data = b"".join(bytes(x) for x in forkrun.stream(
        _upper, src, nodes=%(nodes)r, workers=%(workers)d,
        dpl=%(dpl)r, dpl_nodes=%(dpl_nodes)r, dpl_q="4096", order="index"))
open(%(out)r, "wb").write(data)
print("DONE", len(data))
'''


def py_case(name, inp, expected, wd, mode="map", nodes="@4", workers=4,
            dpl=True, dpl_nodes="", kill=False, lib=None, trace=None,
            kill_delay=0.1):
    out = os.path.join(wd, f"{name}.out")
    err = os.path.join(wd, f"{name}.err")
    pidf = os.path.join(wd, f"{name}.pid")
    driver = os.path.join(wd, f"{name}.driver.py")
    with open(driver, "w") as f:
        f.write(PY_DRIVER % {"repo": REPO, "mode": mode, "src": inp,
                             "out": out, "nodes": nodes, "workers": workers,
                             "dpl": dpl, "dpl_nodes": dpl_nodes})
    env = dict(os.environ)
    env["FORKRUN_TEST_INGEST_PIDFILE"] = pidf
    if lib:
        env["FORKRUN_LIB"] = lib
    if trace:
        env["FR_DIST_TEST_ADMISSION_TRACE"] = trace
    rec = {"case": name}
    with open(err, "wb") as se:
        proc = subprocess.Popen([sys.executable, driver], env=env,
                                stdout=subprocess.PIPE, stderr=se, cwd=wd,
                                text=True)
        if kill:
            victim = None
            t0 = time.time()
            while time.time() - t0 < 30:
                try:
                    ls = open(pidf).read().split()
                    if ls:
                        victim = int(ls[0])
                        break
                except Exception:
                    pass
                time.sleep(0.001)
            rec["victim"] = victim
            if victim:
                time.sleep(kill_delay)
                try:
                    os.kill(victim, signal.SIGSTOP)
                    time.sleep(0.05)
                    os.kill(victim, signal.SIGKILL)
                except ProcessLookupError:
                    rec["victim_already_exited"] = True
        try:
            rec["stdout_tail"] = (proc.communicate(timeout=320)[0] or "")[-200:]
        except subprocess.TimeoutExpired:
            proc.kill()
            rec["stdout_tail"] = "TIMEOUT"
        rec["rc"] = proc.returncode
    got = open(out, "rb").read() if os.path.exists(out) else b""
    rec["exact"] = got == expected
    rec["bytes"] = len(got)
    if kill:
        try:
            rec["pidfile"] = [int(x) for x in open(pidf).read().split()]
        except Exception:
            rec["pidfile"] = []
        rec["exactly_one_replacement"] = len(rec["pidfile"]) == 2
    rec["pass"] = rec["rc"] == 0 and rec["exact"] and \
        (not kill or rec.get("exactly_one_replacement"))
    if trace and os.path.exists(trace):
        targets = set()
        n = 0
        for line in open(trace, errors="replace"):
            if "event=HEAD_PUBLISH" in line:
                n += 1
                for tok in line.split():
                    if tok.startswith("target="):
                        targets.add(tok.split("=", 1)[1])
        rec["head_publish_targets"] = sorted(targets)
        rec["head_publish_count"] = n
    return rec


def ordinary_stream_abort_case(wd, large):
    """Ordinary (non-DPL) NUMA stream: SIGKILL the ingest child
    (identified as the driver child holding the input fd) and require
    abort (nonzero driver exit), never a silent complete result."""
    out = os.path.join(wd, "ordstream.out")
    driver = os.path.join(wd, "ordstream.driver.py")
    with open(driver, "w") as f:
        f.write(PY_DRIVER % {"repo": REPO, "mode": "stream", "src": large,
                             "out": out, "nodes": "@4", "workers": 4,
                             "dpl": False, "dpl_nodes": ""})
    rec = {"case": "ordinary-stream-ingest-kill-aborts"}
    with open(os.path.join(wd, "ordstream.err"), "wb") as se:
        proc = subprocess.Popen([sys.executable, driver], env=dict(os.environ),
                                stdout=subprocess.PIPE, stderr=se, cwd=wd,
                                text=True)
        victim = None
        t0 = time.time()
        while time.time() - t0 < 30 and victim is None:
            for name in os.listdir("/proc"):
                if not name.isdigit():
                    continue
                try:
                    st = open(f"/proc/{name}/stat").read().rsplit(") ", 1)[-1].split()
                    if int(st[1]) != proc.pid:
                        continue
                    fds = [os.readlink(f"/proc/{name}/fd/{fd}")
                           for fd in os.listdir(f"/proc/{name}/fd")]
                    if any(large in x for x in fds):
                        victim = int(name)
                        break
                except Exception:
                    continue
            time.sleep(0.002)
        rec["victim"] = victim
        if victim:
            os.kill(victim, signal.SIGSTOP)
            time.sleep(0.05)
            os.kill(victim, signal.SIGKILL)
        try:
            rec["stdout_tail"] = (proc.communicate(timeout=120)[0] or "")[-300:]
        except subprocess.TimeoutExpired:
            proc.kill()
            rec["stdout_tail"] = "TIMEOUT"
            proc.communicate()
        rec["rc"] = proc.returncode
    rec["pass"] = victim is not None and rec["rc"] not in (0, None)
    return rec


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--workdir", required=True)
    ap.add_argument("--result", required=True)
    ap.add_argument("--test-lib")
    ap.add_argument("--test-frun")
    args = ap.parse_args()
    os.makedirs(args.workdir, exist_ok=True)
    inputs = gen_inputs(args.workdir)
    data = {k: open(v, "rb").read() for k, v in inputs.items()}
    exp_up = {k: v.upper() for k, v in data.items()}
    results = []

    def add(rec):
        results.append(rec)
        print(f"{'PASS' if rec['pass'] else 'FAIL'} {rec['case']} "
              f"rc={rec.get('rc')} exact={rec.get('exact')}", flush=True)

    for name in ("empty", "one", "exactq", "qplus1", "partial", "large"):
        add(bash_case(f"bash-@4-{name}", inputs[name], data[name],
                      args.workdir))
    add(bash_case("bash-@4-noncontig13-small", inputs["small"], data["small"],
                  args.workdir, dpl_nodes="1,3"))
    add(bash_case("bash-@4-restart-large", inputs["large"], data["large"],
                  args.workdir, kill=True))
    for name in ("empty", "one", "exactq", "qplus1", "partial", "large"):
        add(py_case(f"pylocked-@4-{name}", inputs[name], exp_up[name],
                    args.workdir))
    add(py_case("pylocked-@4-noncontig13-small", inputs["small"],
                exp_up["small"], args.workdir, dpl_nodes="1,3"))
    _huge = open(inputs["huge"], "rb").read()
    add(py_case("pylocked-@4-restart-large", inputs["huge"], _huge.upper(),
                args.workdir, nodes="@4", kill=True))
    for name in ("empty", "small", "large"):
        add(py_case(f"pystream-@4-{name}", inputs[name], exp_up[name],
                    args.workdir, mode="stream"))
    add(py_case("pystream-@4-restart-large", inputs["huge"], _huge.upper(),
                args.workdir, mode="stream", kill=True))
    add(ordinary_stream_abort_case(args.workdir, inputs["large"]))
    if args.test_lib and args.test_frun:
        # ownership trace cells on the g6 test build (labelled)
        tr = os.path.join(args.workdir, "own-py.trace")
        rec = py_case("own-pylocked-noncontig13", inputs["small"],
                      exp_up["small"], args.workdir, dpl_nodes="1,3",
                      lib=args.test_lib, trace=tr)
        rec["case"] = "own-pylocked-noncontig13-testbuild"
        rec["pass"] = rec["pass"] and \
            rec.get("head_publish_targets") in (["1", "3"], ["1"], ["3"]) and \
            set(rec.get("head_publish_targets", [])) <= {"1", "3"}
        add(rec)
        trb = os.path.join(args.workdir, "own-bash.trace")
        rec = bash_case("own-bash-noncontig13", inputs["small"], data["small"],
                        args.workdir, dpl_nodes="1,3", frun=args.test_frun,
                        env_extra={"FR_DIST_TEST_ADMISSION_TRACE": trb})
        if os.path.exists(trb):
            targets = set()
            for line in open(trb, errors="replace"):
                if "event=HEAD_PUBLISH" in line:
                    for tok in line.split():
                        if tok.startswith("target="):
                            targets.add(tok.split("=", 1)[1])
            rec["head_publish_targets"] = sorted(targets)
        rec["case"] = "own-bash-noncontig13-testbuild"
        rec["pass"] = rec["pass"] and \
            set(rec.get("head_publish_targets", [])) <= {"1", "3"} and \
            len(rec.get("head_publish_targets", [])) >= 1
        add(rec)

    summary = {
        "cases": results,
        "total": len(results),
        "passed": sum(1 for r in results if r["pass"]),
        "pass": all(r["pass"] for r in results),
        "topology": {
            "online": open("/sys/devices/system/node/online").read().strip(),
            "distance": (open("/sys/devices/system/node/distance").read().strip()
                         if os.path.exists("/sys/devices/system/node/distance")
                         else "unavailable-in-sysfs (numactl reports uniform 10)"),
            "cmdline_fake": "numa=fake=4" in open("/proc/cmdline").read(),
            "kernel": os.uname().release,
        },
    }
    with open(args.result, "w") as f:
        json.dump(summary, f, indent=1)
    print("G7D_MATRIX_PASS" if summary["pass"] else "G7D_MATRIX_FAIL",
          summary["passed"], "/", summary["total"])
    return 0 if summary["pass"] else 3


if __name__ == "__main__":
    sys.exit(main())
