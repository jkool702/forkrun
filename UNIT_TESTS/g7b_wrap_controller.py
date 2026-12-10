#!/usr/bin/env python3
"""G7B production metadata-ring wrap-around controller.

One uninterrupted production-pattern DPL run per cell:
  12000 majors at Q=4096 (49,152,000 B) = 2.93 metadata-ring traversals
  (META_RING_SIZE=4096), with
    * an F-hold episode at the start (scanner-0 scan_claim_major held;
      producer verified blocked on F-NUMA1 at major 2048 with queue PASS)
      -- the deliberately slowed downstream consumer / window pressure,
    * Python cells additionally sleep per payload batch (slow workers),
    * optional kill-after-wrap: SIGKILL at a trace-verified frontier
      major>=5000 (>4096), exactly one production-supervised attach,
      continuation across the 8192 wrap by the replacement.

Evidence: HEAD_PUBLISH majors union-complete 0..11999, slot reuse
(m, m+4096, m+8192 present), per-node q_idx beyond 4096 (queue slot
reuse), EOF_PUBLISH==1, byte-exact output, pidfile discipline.
Reuses only trace/pidfile helpers from g6_controller; supervision is
the production Bash handler / Python _poll_ingest_once in all cells.
"""
import argparse
import json
import os
import shlex
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from g6_controller import (find_enter, has_return, mono_ns, parse_trace,
                           read_pidfile, verify_blocked, wait_pidfile)

Q = 4096
CLAIMS = 12000
BYTES = Q * CLAIMS


def log(timeline, event, **kw):
    e = {"event": event, "mono_ns": mono_ns()}
    e.update(kw)
    timeline.append(e)
    print(f"[g7b] {event} {kw}", flush=True)


class Wrap:
    def __init__(self, args):
        self.args = args
        self.wd = args.workdir
        self.fdir = os.path.join(self.wd, "fdir")
        self.trace = os.path.join(self.wd, "trace.raw")
        self.pidfile = os.path.join(self.wd, "ingest.pid")
        self.out_path = os.path.join(self.wd, "out.txt")
        self.err_path = os.path.join(self.wd, "err.txt")
        self.timeline = []
        self.checks = {}
        self.proc = None

    def launch(self):
        os.makedirs(self.fdir, exist_ok=True)
        if self.args.hold_f:
            open(os.path.join(self.fdir, "ARM"), "w").close()
        inp = os.path.join(self.wd, "input.txt")
        if not os.path.exists(inp):
            with open(inp, "wb") as f:
                nlines = BYTES // 16
                for i in range(0, nlines, 65536):
                    f.write(b"".join(b"l%014d\n" % n
                                     for n in range(i, min(i + 65536, nlines))))
        self.input_path = inp
        env = dict(os.environ)
        env.update({
            "FR_TEST_FHOLD_ARM": "1" if self.args.hold_f else "0",
            "FR_TEST_FHOLD_DIR": self.fdir,
            "FR_DIST_TEST_ADMISSION_TRACE": self.trace,
            "FORKRUN_TEST_INGEST_PIDFILE": self.pidfile,
        })
        log(self.timeline, "launching", frontend=self.args.frontend)
        if self.args.frontend == "bash":
            extra = ("FR_TEST_FHOLD_ARM FR_TEST_FHOLD_DIR "
                     "FR_DIST_TEST_ADMISSION_TRACE "
                     "FORKRUN_TEST_INGEST_PIDFILE "
                     "FORKRUN_TEST_DPL_FRONTIER_OUTFILE "
                     "FORKRUN_NUMA_INGEST FORKRUN_NUMA_INGEST_NODES "
                     "FORKRUN_NUMA_INGEST_CLAIM FORKRUN_NUMA_INGEST_REPORT")
            env.update({
                "FORKRUN_TEST_DPL_FRONTIER_OUTFILE":
                    os.path.join(self.wd, "frontier.out"),
                "FORKRUN_NUMA_INGEST": "distributed-pwrite-lazy",
                "FORKRUN_NUMA_INGEST_NODES": "0,1",
                "FORKRUN_NUMA_INGEST_CLAIM": str(Q),
                "FORKRUN_NUMA_INGEST_REPORT":
                    os.path.join(self.wd, "report.json"),
            })
            cmd = (f"source {shlex.quote(self.args.frun_copy)}; "
                   f"FORKRUN_EXTRA_VARS={shlex.quote(extra)} "
                   f"frun --nodes=@2 -k -l 100 printf '%s\\n' < {shlex.quote(inp)}")
            argv = ["timeout", "-s", "KILL", "600", "bash", "-c", cmd]
            driver_out = self.out_path
        else:
            driver = os.path.join(self.wd, "driver.py")
            with open(driver, "w") as f:
                f.write(_DRIVER % {
                    "repo_python": os.path.join(self.args.repo, "python"),
                    "input": inp, "output": self.out_path,
                    "mode": self.args.frontend})
            env["FORKRUN_LIB"] = self.args.py_lib
            argv = [sys.executable, driver]
            driver_out = os.path.join(self.wd, "driver.stdout")
        with open(driver_out, "wb") as so, open(self.err_path, "wb") as se:
            self.proc = subprocess.Popen(argv, env=env, stdout=so, stderr=se)
        log(self.timeline, "pipeline_started", pid=self.proc.pid)

    def wait_head_major(self, target, pid=None, timeout=300):
        # Tail-read polling: the full trace floods with block records and
        # a full parse loses the race against publish completion.
        import re
        pat = re.compile(rb"event=HEAD_PUBLISH pid=(\d+) .*?major=(\d+)")
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout:
            try:
                size = os.path.getsize(self.trace)
                with open(self.trace, "rb") as f:
                    f.seek(max(0, size - 1048576))
                    chunk = f.read()
                best = None
                for m in pat.finditer(chunk):
                    if pid is None or int(m.group(1)) == pid:
                        mj = int(m.group(2))
                        if mj >= target and (best is None or mj < best):
                            best = mj
                if best is not None:
                    return {"major": str(best), "pid": str(pid or "")}
            except OSError:
                pass
            if self.proc.poll() is not None:
                return None
            time.sleep(0.002)
        return None

    def verified_f_block(self, pid, timeout=180):
        t0 = time.monotonic()
        last = None
        while time.monotonic() - t0 < timeout:
            evs = parse_trace(self.trace)
            pairs = []
            for i, e in enumerate(evs):
                if e["event"] == "ADMISSION_BLOCK" \
                        and e.get("reason") == "FNUMA1" \
                        and e.get("pid") == str(pid) \
                        and e.get("queue_result") == "PASS" \
                        and e.get("meta_evaluated") == "1" \
                        and int(e.get("Qn", 999)) < int(e.get("L", 0)):
                    ent = find_enter(evs[i:], e)
                    if ent is not None:
                        pairs.append(e)
            if pairs:
                b = pairs[-1]
                last = b
                if not has_return(evs, b["pid"], b["tid"], b["seq"]):
                    ok, ev = verify_blocked(self.trace, int(b["pid"]),
                                            int(b["tid"]), b["seq"],
                                            timeout=5)
                    if ok:
                        return b, True, ev
            if self.proc.poll() is not None:
                break
            time.sleep(0.01)
        return last, False, {}

    def run(self):
        result = {"frontend": self.args.frontend,
                  "kill_after_major": self.args.kill_after_major,
                  "hold_f": bool(self.args.hold_f), "workdir": self.wd}
        try:
            self.launch()
            pids = wait_pidfile(self.pidfile, 1, 30, self.proc)
            if not pids:
                raise RuntimeError("ingest pidfile never appeared")
            orig = pids[0]
            self.checks["original_pid"] = orig
            log(self.timeline, "original_ingest", pid=orig)
            if self.args.hold_f:
                b, ok, ev = self.verified_f_block(orig)
                self.checks["f_block_observed"] = b is not None
                self.checks["f_block_fields"] = b
                self.checks["f_genuine_block"] = ok
                self.checks["f_block_evidence"] = ev
                log(self.timeline, "f_block_verified", ok=ok,
                    pid=b["pid"] if b else None, major=b.get("major") if b else None)
                open(os.path.join(self.fdir, "RELEASE"), "w").close()
                log(self.timeline, "f_released")
            if self.args.kill_after_major > 0:
                # Deterministic kill point: SIGSTOP the original ingest as
                # soon as the observed frontier approaches the target, then
                # record the exact frontier at the stop, then SIGKILL.
                # (Polling alone races: publish rate outruns the trace poll
                # and the generation can complete before the kill lands.)
                hit = self.wait_head_major(
                    max(0, self.args.kill_after_major - 200), pid=orig)
                if hit is None:
                    raise RuntimeError("wrap frontier never observed")
                try:
                    os.kill(orig, signal.SIGSTOP)
                    stopped = True
                except ProcessLookupError:
                    stopped = False
                evs = parse_trace(self.trace)
                frontier_at_stop = max(
                    (int(e["major"]) for e in evs
                     if e["event"] == "HEAD_PUBLISH" and e["pid"] == str(orig)),
                    default=-1)
                self.checks["wrap_frontier_observed"] = {
                    "trigger_major": hit["major"],
                    "frontier_at_stop": frontier_at_stop,
                    "sigstop_applied": stopped}
                log(self.timeline, "wrap_frontier_frozen",
                    trigger=hit["major"], frontier=frontier_at_stop,
                    stopped=stopped)
                if frontier_at_stop < 4096:
                    raise RuntimeError(
                        f"kill frontier {frontier_at_stop} not beyond wrap")
                self.checks["kill_mono_ns"] = mono_ns()
                os.kill(orig, signal.SIGKILL)
                log(self.timeline, "sigkill_ingest", pid=orig)
                pids = wait_pidfile(self.pidfile, 2, 60, self.proc)
                self.checks["pidfile"] = pids
                self.checks["exactly_one_replacement"] = len(pids) == 2
                if len(pids) >= 2:
                    log(self.timeline, "replacement_launched", pid=pids[1])
                    hit2 = self.wait_head_major(
                        self.args.kill_after_major + 1, pid=pids[1], timeout=120)
                    self.checks["replacement_progress_beyond_wrap"] = hit2 is not None
            rc = self.proc.wait(timeout=600)
            self.checks["pipeline_rc"] = rc
            log(self.timeline, "pipeline_exited", rc=rc)
        except Exception as e:  # noqa: BLE001
            self.checks["controller_error"] = repr(e)
            log(self.timeline, "controller_error", error=repr(e))
        finally:
            open(os.path.join(self.fdir, "RELEASE"), "w").close()
            if self.proc is not None and self.proc.poll() is None:
                try:
                    self.proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    self.proc.terminate()
                    try:
                        self.proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        self.proc.kill()
                    self.checks["cleanup_killed_direct_child"] = True
        self.validate(result)
        return result

    def validate(self, result):
        data = open(self.input_path, "rb").read()
        got = open(self.out_path, "rb").read() \
            if os.path.exists(self.out_path) else b""
        expected = data if self.args.frontend == "bash" else data.upper()
        self.checks["output_byte_exact"] = got == expected
        self.checks["input_bytes"] = len(data)
        self.checks["output_bytes"] = len(got)
        evs = parse_trace(self.trace)
        heads = [e for e in evs if e["event"] == "HEAD_PUBLISH"]
        majors = sorted(int(e["major"]) for e in heads)
        self.checks["head_publish_total"] = len(majors)
        self.checks["head_publish_union_complete"] = \
            majors == list(range(CLAIMS))
        by_pid = {}
        per_target_max_qidx = {}
        for e in heads:
            by_pid.setdefault(e["pid"], []).append(int(e["major"]))
            t = e.get("target")
            per_target_max_qidx[t] = max(per_target_max_qidx.get(t, -1),
                                         int(e.get("q_idx", -1)))
        self.checks["head_publish_by_pid"] = {
            k: {"count": len(v), "min": min(v), "max": max(v)}
            for k, v in by_pid.items()}
        self.checks["per_target_max_q_idx"] = per_target_max_qidx
        mset = set(majors)
        self.checks["slot_reuse_triples"] = sum(
            1 for m in range(4096)
            if m in mset and m + 4096 in mset and m + 8192 in mset)
        self.checks["meta_ring_size"] = 4096
        eofs = [e for e in evs if e["event"] == "EOF_PUBLISH"]
        self.checks["eof_publish_count"] = len(eofs)
        self.checks["eof_publish"] = eofs
        blocks = [e for e in evs if e["event"] == "ADMISSION_BLOCK"]
        self.checks["f_block_count"] = sum(
            1 for e in blocks if e.get("reason") == "FNUMA1")
        self.checks["queue_block_count"] = sum(
            1 for e in blocks if e.get("reason") == "QUEUE_CAPACITY")
        if os.path.exists(os.path.join(self.wd, "report.json")):
            try:
                self.checks["dpl_report"] = json.load(
                    open(os.path.join(self.wd, "report.json")))
            except Exception as e:
                self.checks["dpl_report_error"] = repr(e)
        if os.path.exists(os.path.join(self.wd, "frontier.out")):
            self.checks["frontier_out"] = open(
                os.path.join(self.wd, "frontier.out")).read()
        self.checks["final_pidfile"] = read_pidfile(self.pidfile)
        result["checks"] = self.checks
        result["timeline"] = self.timeline
        needed = ["output_byte_exact", "head_publish_union_complete",
                  "pipeline_rc"]
        if self.args.hold_f:
            needed += ["f_block_observed", "f_genuine_block"]
        if self.args.kill_after_major > 0:
            needed += ["exactly_one_replacement",
                       "replacement_progress_beyond_wrap"]
        ok = all(self.checks.get(k) is not None
                 and self.checks.get(k) is not False for k in needed) \
            and self.checks.get("pipeline_rc") == 0 \
            and self.checks.get("eof_publish_count") == 1 \
            and self.checks.get("head_publish_total") == CLAIMS \
            and self.checks.get("slot_reuse_triples") == \
                sum(1 for m in range(4096) if m + 8192 < CLAIMS)
        result["pass"] = bool(ok)
        result["needed"] = needed


_DRIVER = '''\
import sys, time
sys.path.insert(0, %(repo_python)r)
import forkrun

def _upper_slow(b):
    time.sleep(0.02)
    return bytes(b.data).upper()

_src = %(input)r
_dst = %(output)r
_mode = %(mode)r
if _mode == "python-locked":
    _out = forkrun.map(_upper_slow, _src, nodes="@2", workers=2, dpl=True,
                       dpl_q="4096", order="index")
    _data = b"".join(bytes(_x) for _x in _out)
else:
    _data = b"".join(bytes(_x) for _x in forkrun.stream(
        _upper_slow, _src, nodes="@2", workers=2, dpl=True, dpl_q="4096",
        order="index"))
with open(_dst, "wb") as _f:
    _f.write(_data)
print("DRIVER_DONE", len(_data))
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--workdir", required=True)
    ap.add_argument("--result", required=True)
    ap.add_argument("--frontend", required=True,
                    choices=["bash", "python-locked", "python-stream"])
    ap.add_argument("--frun-copy")
    ap.add_argument("--py-lib")
    ap.add_argument("--repo", default=os.path.dirname(
        os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--hold-f", action="store_true")
    ap.add_argument("--kill-after-major", type=int, default=5000)
    args = ap.parse_args()
    if args.frontend == "bash" and not args.frun_copy:
        ap.error("--frun-copy required for bash")
    if args.frontend != "bash" and not args.py_lib:
        ap.error("--py-lib required for python frontends")
    os.makedirs(args.workdir, exist_ok=True)
    result = Wrap(args).run()
    with open(args.result, "w") as f:
        json.dump(result, f, indent=1)
    print("G7B_CELL_PASS" if result.get("pass") else "G7B_CELL_FAIL")
    return 0 if result.get("pass") else 3


if __name__ == "__main__":
    sys.exit(main())
