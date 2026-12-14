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
[ "${RAM_MB:-0}" -ge 32768 ] && ok "RAM >= 32 GiB" || warn "RAM < 32 GiB (fixture live-set is ~20 GiB; check free RAM before the large cells)"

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
echo "enabled: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null)"
echo "shmem_enabled: $(cat /sys/kernel/mm/transparent_hugepage/shmem_enabled 2>/dev/null)"
case "$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null)" in
    *always*) ok "THP enabled=always (flip shmem too if needed)" ;;
    *) warn "THP not always -- flip per runbook BEFORE the THP tier (never mid-batch)" ;;
esac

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

echo "=== tmpfs / fixture space ==="
for d in /dev/shm /tmp; do
    if [ -d "$d" ]; then
        avail=$(df --output=avail -m "$d" 2>/dev/null | tail -1)
        echo "$d: ${avail} MiB available"
    fi
done

echo "=== Tier-0 diag pack (delegated; single authoritative probes) ==="
DIAG="$(dirname "$0")/diag/rental_diag.py"
if [ -f "$DIAG" ]; then
    python3 "$DIAG" --quick --probe-dirs /dev/shm,/tmp 2>&1 \
        | grep -E '"(numa_balancing|thp_enabled|governor_cpu0|cpu_steal_jiffies)"|DIAG |"ok": (true|false)' \
        | head -20 \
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
