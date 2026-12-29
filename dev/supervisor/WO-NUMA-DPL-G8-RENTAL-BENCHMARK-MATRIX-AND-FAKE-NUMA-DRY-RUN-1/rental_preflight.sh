#!/usr/bin/env bash
# rental_preflight.sh — first-15-minutes environment audit for the
# physical-NUMA rental (WO-NUMA-DPL-RENTAL-PREP-1, item E).
#
# Run from the repo root on the rental box BEFORE any benchmark:
#     bash dev/supervisor/WO-NUMA-DPL-G8-*/rental_preflight.sh
#
# Prints PASS/WARN/FAIL lines and a final STRATEGY line for the
# substrate build decision tree.  Exit 0 iff no hard FAIL.
# Records go to stdout; tee to results-preflight/preflight.log.
set -u
fail=0
note() { printf '%s %s\n' "$1" "$2"; }
ok()   { note "[PASS]" "$*"; }
warn() { note "[WARN]" "$*"; }
bad()  { note "[FAIL]" "$*"; fail=1; }

echo "=== identity ==="
grep -E "^(NAME|VERSION)=" /etc/os-release 2>/dev/null | tr '\n' ' '; echo
echo "kernel: $(uname -r)  arch: $(uname -m)"
echo "glibc: $(ldd --version 2>/dev/null | head -1)"
echo "bash: $(bash --version | head -1)"
echo "python3: $(python3 --version 2>&1)  gcc: $(gcc --version 2>/dev/null | head -1)"
echo "cpus online: $(nproc)  loadavg: $(cut -d' ' -f1-3 /proc/loadavg)"
RAM_MB=$(awk '/MemTotal/{print int($2/1024)}' /proc/meminfo)
echo "RAM: ${RAM_MB} MiB"
[ "${RAM_MB:-0}" -ge 32768 ] && ok "RAM >= 32 GiB" || warn "RAM < 32 GiB (runtime-targeted live set is checked against 40% of available memory before any fixture work)"

echo "=== memory / cgroup / mempolicy (shared resource_guard) ==="
if command -v python3 >/dev/null 2>&1; then
    while IFS='=' read -r _k _v; do
        case "$_k" in
            MEM_AVAIL_GIB) echo "available memory: ${_v} GiB" ;;
            MEM_BUDGET_GIB) echo "fixture live-set budget (40%): ${_v} GiB" ;;
            MEM_LIMIT_GIB) echo "cgroup memory limit: ${_v}" ;;
            MEM_SOURCE) echo "available-memory source: ${_v}" ;;
            MEMPOLICY_STATUS)
                if [ "$_v" = "ok" ]; then
                    ok "set_mempolicy probe ok (NUMA-aware placement available)"
                elif [ "$_v" = "eperm" ]; then
                    bad "set_mempolicy denied EPERM -- NUMA-aware DPL cells would be affinity-only (mempolicy_ok=0) and invalid aware evidence; fix container/seccomp before rental"
                else
                    bad "set_mempolicy probe failed (${_v}) -- fix before rental"
                fi
                ;;
        esac
    done < <(python3 - "$(cd "$(dirname "$0")" && pwd)" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
import resource_guard as rg
e = rg.environment_capture()
m = e["memory"]
p = e["set_mempolicy_probe"]
print(f"MEM_AVAIL_GIB={m['available_gib']}")
print(f"MEM_BUDGET_GIB={round(m['available_bytes'] * rg.FIXTURE_MEM_FRACTION / 2**30, 2)}")
print(f"MEM_LIMIT_GIB={m['cgroup_limit_bytes']}")
print(f"MEM_SOURCE={m['available_source']}")
print(f"MEMPOLICY_STATUS={p.get('status')}")
PY
)
else
    warn "python3 unavailable -- resource_guard probes skipped"
fi

echo "=== fd limits (G8 192/384-worker budget) ==="
_fd_soft=$(ulimit -Sn 2>/dev/null || echo unknown)
_fd_hard=$(ulimit -Hn 2>/dev/null || echo unknown)
echo "RLIMIT_NOFILE soft=${_fd_soft} hard=${_fd_hard}"
if command -v python3 >/dev/null 2>&1; then
    # Single authoritative estimator: python/forkrun/_fdguard.py (same
    # one the Python frontend and G8 runner use); conservative nodes=8.
    _fd_out=$(python3 - "$(cd "$(dirname "$0")/../../.." && pwd)/python" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from forkrun import _fdguard as g
for w in (192, 384):
    try:
        req = g.check_fd_budget(w, 8)
        print(f"FD_W{w}=ok:{req}")
    except RuntimeError as e:
        print(f"FD_W{w}=fail:{e}")
PY
) || bad "fd budget probe failed: ${_fd_out}"
    while IFS='=' read -r _k _v; do
        case "$_k" in
            FD_W192)
                case "$_v" in
                    ok:*) echo "w192 worker budget: ${_v#ok:} descriptors (OK)" ;;
                    *) bad "${_v#fail:}" ;;
                esac ;;
            FD_W384)
                case "$_v" in
                    ok:*) echo "w384 worker budget: ${_v#ok:} descriptors (OK)" ;;
                    *) warn "w384 worker budget refused by guard: ${_v#fail:} (raise ulimit -n before w384/wscale cells)" ;;
                esac ;;
        esac
    done <<< "$_fd_out"
else
    warn "python3 unavailable -- _fdguard budget probe skipped"
fi
if [ "$_fd_soft" != "unknown" ] && [ "$_fd_hard" != "unknown" ]; then
    case "$_fd_soft" in
        unlimited) _fd_s=999999999 ;; *[!0-9]*) _fd_s=0 ;; *) _fd_s=$_fd_soft ;;
    esac
    if [ "$_fd_s" -lt 8192 ]; then
        warn "soft NOFILE=${_fd_soft} < 8192; runtime guards may pass for small cells but raise ulimit -n 65536 in every launch shell for the campaign"
    fi
fi

echo "=== topology (NPS branch for the runbook adaptation rule) ==="
if command -v numactl >/dev/null 2>&1; then
    numactl -H 2>&1 | grep -E "available nodes|node [0-9]+ cpus|node [0-9]+ size" | head -20
else
    warn "numactl not installed (apt-get install -y numactl)"
fi
for d in /sys/devices/system/node/node[0-9]*; do
    [ -d "$d" ] && echo "node${d##*node}: cpus=$(cat "$d/cpulist" 2>/dev/null) mem=$(cat "$d/meminfo" 2>/dev/null | awk '/MemTotal/{print $4" "$5}')"
done

echo "=== THP ==="
if command -v python3 >/dev/null 2>&1; then
    _thp_out=$(python3 - "$(cd "$(dirname "$0")" && pwd)" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
import resource_guard as rg
t = rg.thp_state()
print(f"THP_ENABLED_RAW={t['thp_enabled_raw']}")
print(f"THP_SHMEM_RAW={t['thp_shmem_enabled_raw']}")
print(f"THP_EFF={t['thp_effective']}")
print(f"THP_SHMEM_EFF={t['thp_shmem_effective']}")
print(f"THP_WRITABLE={t['thp_writable']}")
print("THP_ALWAYS_OK=" + ("true" if (t["thp_effective"] == "always"
      and t["thp_shmem_effective"] == "always") else "false"))
PY
) || bad "THP probe failed: ${_thp_out}"
    while IFS='=' read -r _k _v; do
        case "$_k" in
            THP_ENABLED_RAW) echo "enabled: ${_v}" ;;
            THP_SHMEM_RAW) echo "shmem_enabled: ${_v}" ;;
            THP_EFF) echo "effective enabled: ${_v}" ;;
            THP_SHMEM_EFF) echo "effective shmem: ${_v}" ;;
            THP_ALWAYS_OK)
                if [ "$_v" = "true" ]; then
                    ok "THP effective enabled=always shmem=always"
                else
                    warn "THP effective is not always/always -- primary tier expects always/always; apply per runbook (never mid-outdir) or record qualification; runner --thp-expected always refuses a mislabeled tier"
                fi ;;
            THP_WRITABLE)
                if [ "$_v" = "True" ]; then
                    ok "THP sysfs writable (no-THP tier can be run and restored)"
                else
                    warn "THP sysfs not writable -- no-THP tier unavailable (skip and record; do not fake; env.json captures per-outdir state)"
                fi ;;
        esac
    done <<< "$_thp_out"
else
    warn "python3 unavailable -- THP state probe skipped (inspect sysfs manually)"
fi

echo "=== toolchain / substrate strategy ==="
for t in gcc make python3 git tmux; do
    command -v "$t" >/dev/null 2>&1 && ok "tool present: $t" || warn "missing tool: $t"
done
command -v eu-stack >/dev/null 2>&1 || warn "eu-stack absent (elfutils) -- diagnostics only, not required"
STRATEGY=""
if [ -f /usr/include/bash/config.h ]; then
    ok "bash headers present (/usr/include/bash/config.h)"
    STRATEGY=native-build
elif apt-cache show bash-builtins >/dev/null 2>&1; then
    warn "bash headers missing but apt knows bash-builtins"
    STRATEGY=apt-headers-then-native-build
else
    warn "bash headers missing and no apt bash-builtins candidate"
    STRATEGY=shipped-prebuilt-or-fedora-container
fi
if [ -f python/forkrun/libforkrun_python.so ]; then
    ok "shipped substrate present: $(sha256sum python/forkrun/libforkrun_python.so | cut -c1-16)"
else
    warn "no shipped substrate in tree (gitignored artifact) -- native build required"
fi
echo "STRATEGY=$STRATEGY"
echo "decision tree: native-build -> make -f Makefile.substrate python-substrate"
echo "               apt-headers-then-native-build -> apt-get install -y bash-builtins, then native"
echo "               shipped-prebuilt-or-fedora-container -> transfer prebuilt .so+launcher"
echo "                 (hashes in WO-NUMA-DPL-RENTAL-PREP-1 report) or build in a"
echo "                 fedora container (docker/podman) with bash-devel installed"

echo "=== repo state ==="
git rev-parse HEAD 2>/dev/null | sed 's/^/HEAD /'
git status --porcelain 2>/dev/null | head -3
[ -n "$(git status --porcelain 2>/dev/null)" ] && warn "tree dirty -- release gate requires clean" || ok "tree clean"

echo "=== tmpfs / fixture space / quota ==="
for d in /dev/shm /tmp; do
    if [ -d "$d" ]; then
        avail=$(df --output=avail -m "$d" 2>/dev/null | tail -1)
        iavail=$(df -Pi "$d" 2>/dev/null | awk 'NR==2{print $4}')
        echo "$d: ${avail} MiB available, inodes free=${iavail:-?}"
        [ "${avail:-0}" -ge 1024 ] && ok "$d has >=1 GiB free" || warn "$d has <1 GiB free (runner preflight checks selected scratch budget)"
    fi
done
if command -v python3 >/dev/null 2>&1; then
    while IFS='=' read -r _k _v; do
        case "$_k" in
            FS_PATH) echo "fixture/scratch dir: ${_v}" ;;
            FS_FREE_GIB) echo "  free: ${_v} GiB" ;;
            FS_INODES) echo "  inodes free: ${_v}" ;;
            FS_QUOTA) echo "  quota visibility: ${_v}" ;;
        esac
    done < <(python3 - "$(cd "$(dirname "$0")" && pwd)" <<'PY'
import os, sys
sys.path.insert(0, sys.argv[1])
import resource_guard as rg
dirs = [d for d in (os.environ.get("G8_FIXTURE_DIR"),
                    os.environ.get("G8_FIXTURE_DIR_BLOCK"),
                    os.environ.get("G8_MLBENCH_TMPDIR")) if d]
for d in dirs:
    st = rg.disk_stats(d)
    q = rg.quota_best_effort(d)
    print(f"FS_PATH={st['path']}")
    print(f"FS_FREE_GIB={st['free_gib']}")
    print(f"FS_INODES={st['free_inodes']}")
    print(f"FS_QUOTA={q['raw'] if q['discoverable'] else (q.get('reason') or 'not discoverable')}")
PY
)
fi

echo "=== Tier-0 diag pack (delegated; single authoritative probes) ==="
DIAG="$(dirname "$0")/diag/rental_diag.py"
if [ -f "$DIAG" ]; then
    python3 "$DIAG" --quick --probe-dirs /dev/shm,/tmp 2>&1 \
        | grep -E 'DIAG |"numa_balancing"|"thp_effective"|"thp_shmem_effective"|"thp_writable"|"set_mempolicy_probe"|"ok": (true|false)|"cfr_file_to_memfd"|"sendfile_file_to_memfd"|"MBps"' \
        | head -40 \
        && ok "diag pack ran (full run incl. STREAM: python3 $DIAG --json-out diag.json)" \
        || warn "diag pack failed -- run manually before cells"
else
    warn "diag pack absent at $DIAG"
fi

echo "=== network / push probe ==="
timeout 10 git ls-remote origin HEAD >/dev/null 2>&1 \
    && ok "git remote reachable" || warn "git remote unreachable -- phase pushes will fail; fix before long runs"

if [ "$fail" = 0 ]; then
    echo "PREFLIGHT: no hard failures (warnings above still need operator decisions)"
else
    echo "PREFLIGHT: HARD FAILURES present -- fix before benchmark phases"
fi
exit "$fail"
