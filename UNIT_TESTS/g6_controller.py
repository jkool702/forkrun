#!/usr/bin/env python3
"""WO-NUMA-DPL-G6 combined admission-pressure restart controller.

One uninterrupted production DPL run per cell:

  queue DENY (metadata skipped, scanner tail interlock held)
    -> release queue interlock (metadata hold stays)
    -> queue PASS / F-NUMA1 DENY at major>=2048 (queue capacity available)
    -> producer thread verified blocked inside the real poll()
       (observer WAIT_ENTER + /proc/<pid>/task/<tid>/syscall == __NR_poll,
        no WAIT_RETURN)
    -> SIGKILL the exact original ingest PID
    -> production parent (Bash INGEST_DEATH handler / Python
       _poll_ingest_once) launches exactly one attach-v1 replacement
    -> replacement re-observed blocked on the same F-NUMA1 window
    -> metadata hold released through the f1 mechanism
    -> resume, single EOF sentinel, byte-exact output

Frontends are driven through their real production paths only:
  bash           stock canonical DPL selection (FORKRUN_NUMA_INGEST) on a
                 frun copy whose handler text is production-identical and
                 whose embedded loadable is the g6 test build.
  python-locked  forkrun.map(..., dpl=True, order="index") in a driver
                 subprocess with FORKRUN_LIB=<g6 substrate>.
  python-stream  forkrun.stream(..., dpl=True, order="index"), same.

Cleanup contract: both interlock RELEASE files are always created before
any termination; only exact recorded PIDs are signalled (the ingest PID
for the test kill; the controller's own direct child for failure cleanup).
"""
import argparse
import json
import os
import shlex
import signal
import subprocess
import sys
import time

Q = 4096
N_LINES = 786432          # 786432 * 16 B = 12 MiB -> 3072 claims at Q=4096
META_HALF = 2048


def mono_ns():
    return time.monotonic_ns()


def parse_trace(path):
    out = []
    try:
        with open(path, errors="replace") as f:
            for line in f:
                if not line.startswith("FR_DIST_ADMISSION_TRACE_V1 "):
                    continue
                ev = {}
                for tok in line.split()[1:]:
                    if "=" in tok:
                        k, v = tok.split("=", 1)
                        ev[k] = v
                out.append(ev)
    except FileNotFoundError:
        pass
    return out


def find_enter(events, block):
    for ev in events:
        if ev["event"] == "WAIT_ENTER" and ev.get("pid") == block.get("pid") \
                and ev.get("tid") == block.get("tid") \
                and ev.get("seq") == block.get("seq") \
                and int(ev["mono_ns"]) > int(block["mono_ns"]):
            return ev
    return None


def find_block(events, reason, pid=None, after_mono=0):
    """Latest-first search is avoided: return the first block+enter pair
    (in trace order) at/after after_mono with a matching WAIT_ENTER and
    no prior WAIT_RETURN for that seq after the ENTER."""
    for i, ev in enumerate(events):
        if ev["event"] != "ADMISSION_BLOCK" or ev.get("reason") != reason:
            continue
        if pid is not None and ev.get("pid") != str(pid):
            continue
        if int(ev["mono_ns"]) < after_mono:
            continue
        ent = find_enter(events[i:], ev)
        if ent is not None:
            return ev, ent
    return None, None


def has_return(events, pid, tid, seq):
    return any(ev["event"] == "WAIT_RETURN" and ev.get("pid") == str(pid)
               and ev.get("tid") == str(tid) and ev.get("seq") == str(seq)
               for ev in events)


def verify_blocked(trace_path, pid, tid, seq, timeout=25.0):
    """Independent kernel confirmation that tid is inside poll().

    Requires >=3 samples of /proc/<pid>/task/<tid>/syscall with nr==7
    (__NR_poll on x86-64) spanning >=200 ms, state S, and no WAIT_RETURN
    for the seq in the observer trace. Returns (ok, evidence)."""
    t0 = time.monotonic()
    samples = []
    good_since = None
    while time.monotonic() - t0 < timeout:
        evs = parse_trace(trace_path)
        if has_return(evs, pid, tid, seq):
            return False, {"samples": samples, "reason": "wait_return_seen"}
        try:
            with open(f"/proc/{pid}/task/{tid}/syscall") as f:
                sc = f.read().split()
            nr = sc[0] if sc else "?"
        except OSError as e:
            nr = f"err:{e.errno}"
        try:
            with open(f"/proc/{pid}/task/{tid}/stat") as f:
                state = f.read().split()[2]
        except OSError:
            state = "?"
        now = mono_ns()
        samples.append({"mono_ns": now, "syscall_nr": nr, "state": state})
        if nr == "7" and state == "S":
            if good_since is None:
                good_since = now
            elif now - good_since >= 200_000_000 and len(samples) >= 3:
                return True, {"samples": samples[-6:],
                              "blocked_span_ns": now - good_since}
        else:
            good_since = None
        time.sleep(0.02)
    return False, {"samples": samples[-6:], "reason": "timeout"}


def wait_trace(trace_path, pred, timeout, proc):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        evs = parse_trace(trace_path)
        r = pred(evs)
        if r:
            return r
        if proc.poll() is not None:
            return pred(parse_trace(trace_path))
        time.sleep(0.01)
    return None


def read_pidfile(path):
    try:
        return [int(x) for x in open(path).read().split()]
    except Exception:
        return []


def wait_pidfile(path, n, timeout, proc=None):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        pids = read_pidfile(path)
        if len(pids) >= n:
            return pids
        if proc is not None and proc.poll() is not None:
            return read_pidfile(path)
        time.sleep(0.005)
    return read_pidfile(path)


class _CellAbort(Exception):
    pass


class Cell:
    def __init__(self, args):
        self.args = args
        self.wd = args.workdir
        self.qdir = os.path.join(self.wd, "qdir")
        self.fdir = os.path.join(self.wd, "fdir")
        self.trace = os.path.join(self.wd, "trace.raw")
        self.pidfile = os.path.join(self.wd, "ingest.pid")
        self.indexer_pidfile = os.path.join(self.wd, "indexer.pid")
        self.frontier_out = os.path.join(self.wd, "frontier.out")
        self.report = os.path.join(self.wd, "report.json")
        self.out_path = os.path.join(self.wd, "out.txt")
        self.err_path = os.path.join(self.wd, "err.txt")
        self.timeline = []
        self.checks = {}
        self.proc = None
        self.releases = {}

    def log(self, event, **kw):
        e = {"event": event, "mono_ns": mono_ns(), "wall": time.time()}
        e.update(kw)
        self.timeline.append(e)
        print(f"[g6] {event} {kw}", flush=True)

    def release(self, which):
        d = self.qdir if which == "queue" else self.fdir
        if which not in self.releases:
            open(os.path.join(d, "RELEASE"), "w").close()
            self.releases[which] = mono_ns()
            self.log(f"{which}_released", dir=d)

    def launch(self):
        os.makedirs(self.qdir, exist_ok=True)
        os.makedirs(self.fdir, exist_ok=True)
        for d in (self.qdir, self.fdir):
            open(os.path.join(d, "ARM"), "w").close()
        inp = os.path.join(self.wd, "input.txt")
        if not os.path.exists(inp):
            with open(inp, "wb") as f:
                for i in range(0, N_LINES, 65536):
                    f.write(b"".join(b"l%014d\n" % n
                                     for n in range(i, min(i + 65536, N_LINES))))
        self.input_path = inp
        hook_env = {
            "FR_TEST_QHOLD_ARM": "1",
            "FR_TEST_QHOLD_DIR": self.qdir,
            "FR_TEST_FHOLD_ARM": "1",
            "FR_TEST_FHOLD_DIR": self.fdir,
            "FR_DIST_TEST_ADMISSION_TRACE": self.trace,
            "FORKRUN_TEST_INGEST_PIDFILE": self.pidfile,
        }
        env = dict(os.environ)
        env.update(hook_env)
        self.log("parent_launching", frontend=self.args.frontend)
        if self.args.frontend == "bash":
            extra = " ".join(list(hook_env.keys()) + [
                "FORKRUN_TEST_INDEXER_PIDFILE",
                "FORKRUN_TEST_DPL_FRONTIER_OUTFILE",
                "FORKRUN_NUMA_INGEST",
                "FORKRUN_NUMA_INGEST_NODES",
                "FORKRUN_NUMA_INGEST_CLAIM",
                "FORKRUN_NUMA_INGEST_REPORT",
            ])
            env.update({
                "FORKRUN_TEST_INDEXER_PIDFILE": self.indexer_pidfile,
                "FORKRUN_TEST_DPL_FRONTIER_OUTFILE": self.frontier_out,
                "FORKRUN_NUMA_INGEST": "distributed-pwrite-lazy",
                "FORKRUN_NUMA_INGEST_NODES": ",".join(
                    str(n) for n in range(self.args.nodes)),
                "FORKRUN_NUMA_INGEST_CLAIM": str(Q),
                "FORKRUN_NUMA_INGEST_REPORT": self.report,
            })
            cmd = (
                f"source {shlex.quote(self.args.frun_copy)}; "
                f"FORKRUN_EXTRA_VARS={shlex.quote(extra)} "
                f"frun --nodes=@{self.args.nodes} -k -l 100 printf '%s\\n' < {shlex.quote(inp)}"
            )
            argv = ["timeout", "-s", "KILL", "240", "bash", "-c", cmd]
        else:
            driver = os.path.join(self.wd, "driver.py")
            with open(driver, "w") as f:
                f.write(_DRIVER % {
                    "repo_python": os.path.join(self.args.repo, "python"),
                    "input": inp, "output": self.out_path,
                    "mode": self.args.frontend, "nodes": self.args.nodes,
                })
            env["FORKRUN_LIB"] = self.args.py_lib
            argv = [sys.executable, driver]
        # Bash: payload IS stdout (out.txt). Python: driver writes the
        # payload file itself; its stdout goes to a separate log so the
        # driver's final print cannot splice into the payload.
        driver_out = self.out_path if self.args.frontend == "bash" \
            else os.path.join(self.wd, "driver.stdout")
        with open(driver_out, "wb") as so, open(self.err_path, "wb") as se:
            self.proc = subprocess.Popen(argv, env=env, stdout=so, stderr=se)
        self.log("pipeline_child_started", pid=self.proc.pid)

    # -- sequencing ---------------------------------------------------------
    def _block_pairs(self, evs, reason):
        pairs = []
        for i, ev in enumerate(evs):
            if ev["event"] != "ADMISSION_BLOCK" or ev.get("reason") != reason:
                continue
            ent = find_enter(evs[i:], ev)
            if ent is not None:
                pairs.append((ev, ent))
        return pairs

    def verified_block(self, reason, pid=None, after=0, timeout=120):
        """Find a block+enter pair for `reason` whose wait genuinely stays
        in poll(): token wakes (preseed/thief writes) legitimately return
        early waits, so selection always re-takes the LATEST enter and
        re-verifies until one wait persists. Returns (block, ok, evidence)."""
        def accept(b):
            if pid is not None and b.get("pid") != str(pid):
                return False
            if int(b["mono_ns"]) < after:
                return False
            if reason == "QUEUE_CAPACITY":
                return b.get("queue_result") == "DENY" \
                    and b.get("meta_evaluated") == "0" \
                    and int(b.get("Qn", -1)) >= int(b.get("L", 0))
            return b.get("queue_result") == "PASS" \
                and b.get("meta_evaluated") == "1" \
                and int(b.get("Qn", 999)) < int(b.get("L", 0)) \
                and int(b.get("major", 0)) >= META_HALF + int(b.get("oldest", 0))

        t0 = time.monotonic()
        last_pair, last_ev = None, {}
        while time.monotonic() - t0 < timeout:
            evs = parse_trace(self.trace)
            pairs = [(b, e) for b, e in self._block_pairs(evs, reason)
                     if accept(b)]
            if pairs:
                b, e = pairs[-1]
                last_pair = b
                if not has_return(evs, b["pid"], b["tid"], b["seq"]):
                    ok, last_ev = verify_blocked(
                        self.trace, int(b["pid"]), int(b["tid"]), b["seq"],
                        timeout=5)
                    if ok:
                        return b, True, last_ev
                    if last_ev.get("reason") != "wait_return_seen":
                        # syscall never showed poll: keep retrying briefly
                        # (thread may have been between waits), but do not
                        # spin forever on a wrong TID.
                        pass
            if self.proc.poll() is not None:
                break
            time.sleep(0.01)
        return last_pair, False, last_ev

    def stage_queue_block(self):
        b, ok, ev = self.verified_block("QUEUE_CAPACITY", timeout=60)
        self.checks["queue_block_observed"] = b is not None
        if b:
            self.checks["queue_block_fields"] = b
        self.checks["queue_genuine_block"] = ok
        if ev:
            self.checks["queue_block_evidence"] = ev
        if b:
            self.log("queue_block_verified", ok=ok, pid=b["pid"],
                     tid=b["tid"], seq=b["seq"], major=b.get("major"))
        return b if ok else None

    def stage_meta_block(self, pid, after=0):
        return self.verified_block("FNUMA1", pid=pid, after=after,
                                   timeout=120)

    @staticmethod
    def _descendants(root):
        ppid = {}
        try:
            names = os.listdir("/proc")
        except OSError:
            return []
        for n in names:
            if not n.isdigit():
                continue
            try:
                with open(f"/proc/{n}/stat") as f:
                    parts = f.read().rsplit(") ", 1)[-1].split()
                ppid[int(n)] = int(parts[1])   # ppid field after state
            except Exception:
                continue
        out, frontier = [], [root]
        seen = {root}
        while frontier:
            nxt = []
            for p in frontier:
                for pid, pp in ppid.items():
                    if pp == p and pid not in seen:
                        seen.add(pid)
                        out.append(pid)
                        nxt.append(pid)
            frontier = nxt
        return out

    @staticmethod
    def _proc_snapshot(pid):
        """Read-only /proc snapshot of one process + its threads.
        Never signals, never reads eventfd contents (identity only)."""
        info = {"pid": pid}
        base = f"/proc/{pid}"
        try:
            with open(f"{base}/stat") as f:
                parts = f.read().rsplit(") ", 1)[-1].split()
            info["state"] = parts[0]
            info["ppid"] = int(parts[1])
        except Exception as e:
            info["stat_error"] = repr(e)
            return info
        try:
            info["wchan"] = open(f"{base}/wchan").read().strip()
        except Exception:
            pass
        try:
            info["cmdline"] = open(f"{base}/cmdline", "rb").read() \
                .replace(b"\x00", b" ").decode(errors="replace").strip()
        except Exception:
            pass
        try:
            info["fds"] = {fd: os.readlink(f"{base}/fd/{fd}")
                           for fd in sorted(os.listdir(f"{base}/fd"),
                                            key=lambda x: int(x)
                                            if x.isdigit() else 0)}
        except Exception:
            pass
        threads = {}
        try:
            for tid in os.listdir(f"{base}/task"):
                t = {}
                try:
                    t["syscall"] = open(f"{base}/task/{tid}/syscall") \
                        .read().strip()
                except Exception as e:
                    t["syscall_error"] = repr(e)
                try:
                    t["state"] = open(f"{base}/task/{tid}/stat") \
                        .read().rsplit(") ", 1)[-1].split()[0]
                except Exception:
                    pass
                try:
                    t["wchan"] = open(f"{base}/task/{tid}/wchan") \
                        .read().strip()
                except Exception:
                    pass
                threads[tid] = t
        except Exception:
            pass
        info["threads"] = threads
        return info

    def snapshot_diagnostics(self, descendants):
        """G7A failure-time snapshot, taken before any kill. Written to
        <workdir>/failure-diagnostics.json and returned for result.json."""
        evs = parse_trace(self.trace)
        from collections import Counter
        counts = Counter(e["event"] for e in evs)
        last_enter_no_return = None
        for e in reversed(evs):
            if e["event"] == "WAIT_ENTER" and not has_return(
                    evs, e["pid"], e["tid"], e["seq"]):
                last_enter_no_return = e
                break
        heads = {}
        for e in evs:
            if e["event"] == "HEAD_PUBLISH":
                h = heads.setdefault(e["pid"], {"count": 0, "max_major": -1})
                h["count"] += 1
                h["max_major"] = max(h["max_major"], int(e["major"]))
        snap = {
            "mono_ns": mono_ns(),
            "phase_checks": {k: v for k, v in self.checks.items()
                             if k not in ("queue_block_evidence",
                                          "meta_block_evidence")},
            "driver_pid": self.proc.pid if self.proc else None,
            "descendant_pids": descendants,
            "processes": {},
            "trace_path": self.trace,
            "trace_event_counts": dict(counts),
            "trace_lines": len(evs),
            "trace_tail": evs[-50:],
            "last_wait_enter_without_return": last_enter_no_return,
            "head_publish_by_pid": heads,
            "pidfile": read_pidfile(self.pidfile),
            "release_dirs": {},
            "timeline": self.timeline[-20:],
        }
        pids = set(descendants)
        if self.proc is not None:
            pids.add(self.proc.pid)
        for pid in read_pidfile(self.pidfile):
            pids.add(pid)
        for pid in sorted(pids):
            snap["processes"][str(pid)] = self._proc_snapshot(pid)
        for name, d in (("queue", self.qdir), ("fnuma1", self.fdir)):
            try:
                snap["release_dirs"][name] = {
                    n: os.stat(os.path.join(d, n)).st_mtime_ns
                    for n in sorted(os.listdir(d))}
            except Exception as e:
                snap["release_dirs"][name] = repr(e)
        try:
            with open(os.path.join(self.wd, "failure-diagnostics.json"),
                      "w") as f:
                json.dump(snap, f, indent=1, default=str)
        except Exception:
            pass
        self.log("failure_diagnostics_captured",
                 pids=sorted(pids), trace_lines=len(evs))
        return {"path": os.path.join(self.wd, "failure-diagnostics.json"),
                "trace_event_counts": dict(counts),
                "last_wait_enter_without_return": last_enter_no_return}

    def kill_ingest(self, pid):
        self.log("sigkill_ingest", pid=pid)
        self.checks["kill_mono_ns"] = mono_ns()
        os.kill(pid, signal.SIGKILL)

    def run(self):
        result = {"frontend": self.args.frontend,
                  "queue_kill": bool(self.args.queue_kill),
                  "workdir": self.wd}
        try:
            self.launch()
            pids = wait_pidfile(self.pidfile, 1, 30, self.proc)
            self.checks["original_pidfile"] = pids
            if not pids:
                self.checks["original_ingest_pid"] = False
                raise _CellAbort
            orig = pids[0]
            self.checks["original_ingest_pid"] = orig
            self.log("original_ingest_launched", pid=orig)

            qb = self.stage_queue_block()
            if qb is None:
                raise _CellAbort
            if self.args.queue_kill:
                self.kill_ingest(orig)
                pids = wait_pidfile(self.pidfile, 2, 30, self.proc)
                self.checks["pidfile_after_restart"] = pids
                self.checks["exactly_one_replacement"] = len(pids) == 2
                if len(pids) >= 2:
                    self.checks["replacement_pid"] = pids[1]
                # Sequence the releases: queue first, confirm the
                # replacement is publishing, then release the metadata
                # hold (mirrors the combined cell; avoids releasing both
                # gates into replacement startup).
                self.release("queue")
                repl = self.checks.get("replacement_pid")

                def repl_progress(evs):
                    return any(ev.get("pid") == str(repl)
                               and ev["event"] in ("HEAD_PUBLISH", "ADMISSION_PASS")
                               and int(ev["mono_ns"]) > self.releases["queue"]
                               for ev in evs)
                self.checks["replacement_progress_after_queue_release"] = \
                    bool(repl is not None and
                         wait_trace(self.trace, repl_progress, 30, self.proc))
                self.release("fnuma1")
            else:
                self.release("queue")
                # scanner tail progress must be observable after Q release
                def tail_pred(evs):
                    return any(ev["event"] == "HEAD_PUBLISH"
                               and int(ev["mono_ns"]) > self.releases["queue"]
                               for ev in evs)
                self.checks["head_publish_after_queue_release"] = \
                    bool(wait_trace(self.trace, tail_pred, 30, self.proc))
                mb, ok, ev = self.stage_meta_block(orig)
                self.checks["meta_block_observed"] = mb is not None
                if mb:
                    self.checks["meta_block_fields"] = mb
                    self.checks["meta_genuine_block"] = ok
                    self.checks["meta_block_evidence"] = ev
                    self.log("meta_block_verified", ok=ok, pid=mb["pid"],
                             tid=mb["tid"], seq=mb["seq"], major=mb.get("major"))
                    if ok:
                        self.kill_ingest(orig)
                if not self.checks.get("meta_genuine_block"):
                    raise _CellAbort
                # production supervision: parent reaps + launches replacement
                pids = wait_pidfile(self.pidfile, 2, 30, self.proc)
                self.checks["pidfile_after_restart"] = pids
                self.checks["exactly_one_replacement"] = len(pids) == 2
                if len(pids) >= 2:
                    repl = pids[1]
                    self.checks["replacement_pid"] = repl
                    self.log("replacement_launched", pid=repl)
                    # indexer continuity sample (bash pidfile hook)
                    idx = read_pidfile(self.indexer_pidfile)
                    self.checks["indexer_pids"] = idx
                    self.checks["indexer_alive_at_replacement"] = [
                        os.path.exists(f"/proc/{p}") for p in idx]
                    # replacement re-blocks on the same F-NUMA1 window?
                    rb, rok, rev = self.stage_meta_block(
                        repl, after=self.checks["kill_mono_ns"])
                    self.checks["replacement_meta_block_observed"] = rb is not None
                    if rb:
                        self.checks["replacement_block_fields"] = rb
                        self.checks["replacement_genuine_block"] = rok
                        self.log("replacement_block_verified", ok=rok,
                                 pid=rb["pid"], tid=rb["tid"], seq=rb["seq"])
                    else:
                        self.log("replacement_block_not_observed")
                self.release("fnuma1")
                # authoritative progress + resume evidence in trace
                def resume_pred(evs):
                    if "replacement_pid" not in self.checks:
                        return False
                    return any(ev["event"] == "ADMISSION_PASS"
                               and ev.get("pid") == str(self.checks["replacement_pid"])
                               and int(ev["mono_ns"]) > self.releases.get("fnuma1", 0)
                               for ev in evs)
                self.checks["replacement_resumed_after_release"] = bool(
                    wait_trace(self.trace, resume_pred, 60, self.proc))

            rc = self.proc.wait(timeout=self.args.wait_timeout)
            self.checks["pipeline_rc"] = rc
            self.log("pipeline_exited", rc=rc)
        except _CellAbort:
            pass
        except Exception as e:  # noqa: BLE001 - record, then cleanup below
            self.checks["controller_error"] = repr(e)
            self.log("controller_error", error=repr(e))
        finally:
            # cleanup order: releases first, then (failure only) direct
            # child, then any still-live exact descendant PIDs (orphaned
            # pipeline grandchildren would otherwise leak blocked).
            self.release("queue")
            self.release("fnuma1")
            descendants = []
            if self.proc is not None and self.proc.poll() is None:
                descendants = self._descendants(self.proc.pid)
                try:
                    self.proc.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    # G7A: preserve full failure-time diagnostics BEFORE
                    # any process is killed.
                    self.checks["failure_diagnostics"] = \
                        self.snapshot_diagnostics(descendants)
                    self.proc.terminate()
                    try:
                        self.proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        self.proc.kill()
                        self.proc.wait(timeout=5)
                    self.checks["cleanup_killed_direct_child"] = True
            leaked = []
            for _pid in descendants:
                if os.path.exists(f"/proc/{_pid}"):
                    try:
                        os.kill(_pid, signal.SIGKILL)
                        leaked.append(_pid)
                    except OSError:
                        pass
            if leaked:
                self.checks["cleanup_killed_descendants"] = leaked
        self.validate(result)
        return result

    def validate(self, result):
        if not hasattr(self, "input_path"):
            result["checks"] = self.checks
            result["timeline"] = self.timeline
            result["pass"] = False
            return
        data = open(self.input_path, "rb").read()
        try:
            got = open(self.out_path, "rb").read()
        except OSError:
            got = b""
        if self.args.frontend == "bash":
            exact = got == data
            expected = data
        else:
            expected = data.upper()
            exact = got == expected
            if not exact:
                # sorted-lines exactness is reported separately, never
                # silently substituted (stream order=index should be exact)
                exact_sorted = sorted(got.splitlines(keepends=True)) == \
                    sorted(expected.splitlines(keepends=True))
                self.checks["output_sorted_lines_exact"] = exact_sorted
            else:
                self.checks["output_sorted_lines_exact"] = True
        self.checks["output_byte_exact"] = bool(exact and len(got) == len(expected))
        self.checks["input_bytes"] = len(data)
        self.checks["output_bytes"] = len(got)
        evs = parse_trace(self.trace)
        heads = [e for e in evs if e["event"] == "HEAD_PUBLISH"]
        by_pid = {}
        for e in heads:
            by_pid.setdefault(e["pid"], []).append(int(e["major"]))
        self.checks["head_publish_by_pid"] = {
            k: {"count": len(v), "min": min(v), "max": max(v)}
            for k, v in by_pid.items()}
        all_majors = sorted(int(e["major"]) for e in heads)
        self.checks["head_publish_union_complete"] = \
            all_majors == list(range(len(all_majors)))
        self.checks["head_publish_total"] = len(all_majors)
        eofs = [e for e in evs if e["event"] == "EOF_PUBLISH"]
        self.checks["eof_publish_count"] = len(eofs)
        self.checks["eof_publish"] = eofs
        if os.path.exists(self.report):
            try:
                self.checks["dpl_report"] = json.load(open(self.report))
            except Exception as e:
                self.checks["dpl_report_error"] = repr(e)
        if os.path.exists(self.frontier_out):
            self.checks["frontier_out"] = open(self.frontier_out).read()
        attach_rec = self.frontier_out + ".attach"
        if os.path.exists(attach_rec):
            self.checks["frontier_attach"] = open(attach_rec).read()
        pids = read_pidfile(self.pidfile)
        self.checks["final_pidfile"] = pids
        self.checks["pidfile_exactly_two"] = len(pids) == 2
        # premature/stale wake accounting for the replaced generation
        self.checks["wait_return_total"] = sum(
            1 for e in evs if e["event"] == "WAIT_RETURN")
        result["checks"] = self.checks
        result["timeline"] = self.timeline
        needed = ["queue_block_observed", "queue_genuine_block",
                  "original_ingest_pid", "output_byte_exact",
                  "eof_publish_count", "pidfile_exactly_two",
                  "head_publish_union_complete"]
        if self.args.queue_kill:
            needed += ["exactly_one_replacement", "pipeline_rc",
                       "replacement_progress_after_queue_release"]
        else:
            needed += ["meta_block_observed", "meta_genuine_block",
                       "exactly_one_replacement",
                       "replacement_resumed_after_release", "pipeline_rc"]
        ok = all(self.checks.get(k) is not None and self.checks.get(k) is not False
                 for k in needed) \
            and self.checks.get("eof_publish_count") == 1 \
            and self.checks.get("pipeline_rc") == 0 \
            and self.checks.get("head_publish_total") == len(data) // Q
        result["pass"] = bool(ok)
        result["needed"] = needed


_DRIVER = '''\
import sys
sys.path.insert(0, %(repo_python)r)
import forkrun

def _upper(b):
    return bytes(b.data).upper()

_src = %(input)r
_dst = %(output)r
_mode = %(mode)r
if _mode == "python-locked":
    _out = forkrun.map(_upper, _src, nodes="@%(nodes)d", workers=4, dpl=True,
                       dpl_q="4096", order="index")
    _data = b"".join(bytes(_x) for _x in _out)
else:
    _data = b"".join(bytes(_x) for _x in forkrun.stream(
        _upper, _src, nodes="@%(nodes)d", workers=4, dpl=True, dpl_q="4096",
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
    ap.add_argument("--queue-kill", action="store_true")
    ap.add_argument("--nodes", type=int, default=2)
    ap.add_argument("--wait-timeout", type=int, default=180,
                    help="bounded pipeline wait after releases (G7A soak: 60)")
    args = ap.parse_args()
    if args.frontend == "bash" and not args.frun_copy:
        ap.error("--frun-copy required for bash")
    if args.frontend != "bash" and not args.py_lib:
        ap.error("--py-lib required for python frontends")
    os.makedirs(args.workdir, exist_ok=True)
    cell = Cell(args)
    result = cell.run()
    with open(args.result, "w") as f:
        json.dump(result, f, indent=1)
    print("G6_CELL_PASS" if result.get("pass") else "G6_CELL_FAIL")
    return 0 if result.get("pass") else 3


if __name__ == "__main__":
    sys.exit(main())
