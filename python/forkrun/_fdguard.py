"""File-descriptor preflight guard (G8 rental readiness).

Single authoritative Python implementation of the RLIMIT_NOFILE
estimate/decision.  The Bash frontend mirrors this arithmetic in
frun.bash because it has no Python dependency; tests pin both paths.

The estimate is intentionally conservative: measured parent fd usage
is ~2 per worker (Python: one output memfd + one death-pipe read end;
Bash: one output memfd + one worker-pipe read end) plus per-node helper
pipes and engine descriptors.  We budget 6 per worker + 8 per node +
64 fixed safety descriptors over the live parent fd count.  At 8 nodes
this is ~1,280 + open fds for 192 workers and ~2,432 + open fds for 384
workers; a 1,024 soft limit therefore refuses 192 workers (and any
lower limit refuses before worker/fixture work begins).
"""
from __future__ import annotations

import os
import resource

FDS_PER_WORKER = 6
FDS_PER_NODE = 8
FIXED_FD_MARGIN = 64


def _current_open_fds() -> int:
    try:
        # listdir transiently opens the directory itself; the listing
        # includes that descriptor.
        n = len(os.listdir("/proc/self/fd")) - 1
        return max(n, 0)
    except OSError:
        return 32


def effective_worker_estimate(workers, num_nodes=1) -> tuple[int, int]:
    """Normalized (workers, nodes) used only for the fd estimate."""
    try:
        nodes = int(num_nodes)
    except (TypeError, ValueError):
        nodes = 1
    if nodes < 1:
        nodes = 1
    if workers is None:
        try:
            base = os.cpu_count() or 4
        except NotImplementedError:
            base = 4
        base = max(1, min(base, 64))
    else:
        base = max(1, int(workers))
    if nodes > 1 and base < nodes:
        base = nodes
    return base, nodes


def estimate_required_fds(workers, num_nodes=1) -> int:
    eff_workers, nodes = effective_worker_estimate(workers, num_nodes)
    return (_current_open_fds() + FDS_PER_WORKER * eff_workers
            + FDS_PER_NODE * nodes + FIXED_FD_MARGIN)


def check_fd_budget(workers, num_nodes=1, *, label="forkrun") -> int:
    """Fail fast before worker/reactor creation if RLIMIT_NOFILE is low.

    Checks soft and hard limits separately and never attempts to raise
    a limit (raising may require privilege).  Returns the estimate on
    success; raises RuntimeError with an actionable diagnostic on
    insufficiency.
    """
    required = estimate_required_fds(workers, num_nodes)
    eff_workers, nodes = effective_worker_estimate(workers, num_nodes)
    try:
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    except (OSError, ValueError):
        return required
    inf = resource.RLIM_INFINITY
    soft_ok = (soft == inf) or (soft >= required)
    if soft_ok:
        return required
    hard_ok = (hard == inf) or (hard >= required)
    if not hard_ok:
        raise RuntimeError(
            f"{label}: RLIMIT_NOFILE hard limit {hard} is below the "
            f"required {required} descriptors for workers={eff_workers} "
            f"nodes={nodes} (soft={soft}). This limit cannot be raised "
            f"by the process; lower workers/nodes or raise the hard "
            f"limit externally before running.")
    raise RuntimeError(
        f"{label}: RLIMIT_NOFILE soft limit {soft} is below the "
        f"required {required} descriptors for workers={eff_workers} "
        f"nodes={nodes} (hard limit {hard}). Raise the soft limit in "
        f"this shell before running (e.g. `ulimit -n {required}` or "
        f"higher); refusing to start workers.")
