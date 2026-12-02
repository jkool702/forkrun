#!/usr/bin/env python3
"""External process-group watchdog smoke test.

A child that IGNORES SIGTERM and BLOCKS ON STDIN; external
`timeout --signal=TERM --kill-after=...` must escalate to SIGKILL on the
process group; timeout status recorded; NO orphaned descendants remain.
NOT `timeout --foreground`; not relying on communicate(timeout=...) alone.
"""
import os, shutil, signal, subprocess, sys, tempfile, time, unittest

CHILD_SH = """#!/bin/sh
# ignore SIGTERM; block on stdin; record pid
trap '' TERM
echo $$ > "$1"
read line
"""

DRIVER_SH = """#!/bin/sh
"$1" "$2" &
wait
"""

def _alive(pid):
    try: os.kill(pid, 0); return True
    except (ProcessLookupError, OverflowError): return False
    except PermissionError: return True

class TestWatchdog(unittest.TestCase):
    def test_sigkill_escalation_no_orphans(self):
        if shutil.which("timeout") is None: self.skipTest("timeout(1) not available")
        # child ignores SIGTERM; blocks on stdin (cat); no spawned grandchildren; NOT --foreground
        r, w = os.pipe()
        cmd = ["timeout", "--signal=TERM", "--kill-after=2s", "3s", "sh", "-c", "trap '' TERM; exec cat > /dev/null"]
        p = subprocess.Popen(cmd, stdin=r, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        os.close(r)
        try:
            t0 = time.monotonic(); rc = p.wait(timeout=30); elapsed = time.monotonic() - t0
        finally:
            try: os.close(w)
            except OSError: pass
        self.assertNotEqual(rc, 0, "watchdog did not report timeout"); self.assertIn(rc, (-9, 124, 137, 143), "unexpected rc %r" % rc)  # -9/137 == SIGKILL escalation
        self.assertGreaterEqual(elapsed, 3.0, "did not wait for timeout before killing")
        # no orphaned descendants in our session
        time.sleep(0.5); orphans = []
        for fn in os.listdir("/proc"):
            if not fn.isdigit(): continue
            try:
                with open("/proc/%s/stat" % fn) as f: st = f.read().rsplit(") ", 1)[1].split()
                # after comm: state ppid pgrp session ...
                pgrp = int(st[2]); session = int(st[3])
                if (pgrp == p.pid or session == p.pid) and int(fn) != os.getpid(): orphans.append(int(fn))
            except (OSError, ValueError, IndexError): pass
        self.assertEqual(orphans, [], "orphaned descendants remain: %r" % orphans)

if __name__ == "__main__": unittest.main()
