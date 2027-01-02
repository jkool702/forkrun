#!/usr/bin/env bash
# rental_startup.sh -- barebones C7a.metal-48xl (Ubuntu 24.04) rental prep.
#
# Run as the default non-root SSH user (passwordless sudo), from anywhere:
#
#   GH_TOKEN=... GIT_USER_NAME="..." GIT_USER_EMAIL="..." \
#     [OPENCODE_AUTH_FILE=/path/to/opencode-auth.json] \
#     [RENTAL_START_SHA=<40-char start sha>] \
#     bash rental_startup.sh
#
# Required env:
#   GH_TOKEN          repo-scoped GitHub token (used only by askpass helper;
#                     stored mode-600 at ~/.config/forkrun/gh_token, never in
#                     a URL or git argv)
#   GIT_USER_NAME     git commit author name (or existing global git config)
#   GIT_USER_EMAIL    git commit author email (or existing global git config)
# Optional env:
#   OPENCODE_AUTH_FILE  JSON produced by `opencode auth export` on the dev box
#   OPENCODE_AUTH_JSON  same JSON as a string (alternative to the file)
#   OPENCODE_MODEL      optional `provider/model#variant` written to a fresh
#                       ~/.config/opencode/opencode.json (never overwrites an
#                       existing config)
#   RENTAL_START_SHA    expected 40-char start commit (validated on fresh clone;
#                       default = branch tip)
#   BRANCH              default WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
#   REPO_URL            default https://github.com/jkool702/forkrun.git
#   RAMDISK             default /mnt/ramdisk
#   RAMDISK_SIZE        default 16G
#   REPO_DIR            default $RAMDISK/forkrun
#   GIT_USER_NAME / GIT_USER_EMAIL may be omitted if already configured globally.
# Testing-only overrides (not for the real rental):
#   SKIP_ROOT_TWEAKS=1  skip THP/sysctl/limits writes (container smoke tests)
#   MOUNT_RAMDISK=0     use an existing directory instead of mounting tmpfs
#
# It performs:
#   1. root tweaks FIRST: THP enabled+shmem=always, perf_event_paranoid=1,
#      nofile limits (65536), disable Ubuntu apt/unattended upgrade timers
#   2. mount a tmpfs at /mnt/ramdisk (repo lives in RAM)
#   3. apt packages for Ubuntu 24.04 (build/python/bash headers/tmux/xxhash/
#      perf/FlameGraph runtime)
#   4. git askpass + commit identity, full-history clone of the branch
#   5. build Python substrate + cleanroom launcher + UDF helper
#   6. clone pinned FlameGraph commit to ~/FlameGraph
#   7. install latest OpenCode V2 + symlink /usr/local/bin/opencode;
#      optionally import OpenCode auth / write model config
#   8. write ~/rental-startup.env and ~/rental_initial_prompt.md
#
# It intentionally does NOT start OpenCode or run any benchmark/preflight;
# start OpenCode manually, choose a model, and paste the generated prompt.

set -euo pipefail
umask 022

if [ "$(id -u)" -eq 0 ]; then
    echo "FATAL: run as the non-root SSH user (e.g. ubuntu), not root." >&2
    exit 1
fi

REPO_URL="${REPO_URL:-https://github.com/jkool702/forkrun.git}"
BRANCH="${BRANCH:-WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1}"
RAMDISK="${RAMDISK:-/mnt/ramdisk}"
RAMDISK_SIZE="${RAMDISK_SIZE:-16G}"
REPO_DIR="${REPO_DIR:-$RAMDISK/forkrun}"
G8_REL="dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1"
FLAMEGRAPH_COMMIT="41fee1f99f9276008b7cd112fca19dc3ea84ac32"
PROMPT_FILE="$HOME/rental_initial_prompt.md"
ENV_FILE="$HOME/rental-startup.env"

log() { printf '\n=== %s ===\n' "$*"; }
warn() { printf 'WARNING: %s\n' "$*" >&2; }
die() { printf 'FATAL: %s\n' "$*" >&2; exit 1; }

[ -n "${GH_TOKEN:-}" ] || die "GH_TOKEN is required (repo-scoped GitHub token)"
command -v sudo >/dev/null 2>&1 || die "sudo is required"
# Probe passwordless sudo with `sudo -n true`, NOT `sudo -v`: on the
# Ubuntu 24.04 cloud image the user matches both the `%sudo` group rule
# (password) and cloud-init's later `NOPASSWD: ALL`; `sudo -v` still
# demands a password there, while every actual `sudo <cmd>` succeeds.
sudo -n true 2>/dev/null || \
    die "passwordless sudo is required on the rental box (sudo -n true failed)"

# Preserve original T0 across reruns.
if [ -f "$ENV_FILE" ]; then
    # shellcheck disable=SC1090
    . "$ENV_FILE" || true
fi
T0_ISO="${T0_ISO:-$(date --iso-8601=seconds)}"
T0_EPOCH="${T0_EPOCH:-$(date +%s)}"
INSTANCE_ID="${INSTANCE_ID:-}"
INSTANCE_TYPE="${INSTANCE_TYPE:-}"

# ---------------------------------------------------------------------------
# 1. Root tweaks FIRST (THP before apt/preflight/diag per runbook).
# ---------------------------------------------------------------------------
log "root tweaks: THP, perf_event_paranoid, file limits, apt timers"
if [ "${SKIP_ROOT_TWEAKS:-0}" = "1" ]; then
    warn "SKIP_ROOT_TWEAKS=1: skipping THP/perf_event_paranoid/limits writes"
else
    printf 'always\n' | sudo tee /sys/kernel/mm/transparent_hugepage/enabled >/dev/null
    printf 'always\n' | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled >/dev/null
    grep -q '\[always\]' /sys/kernel/mm/transparent_hugepage/enabled \
        || die "THP enabled is not [always] after write"
    grep -q '\[always\]' /sys/kernel/mm/transparent_hugepage/shmem_enabled \
        || die "THP shmem_enabled is not [always] after write"

    printf 'kernel.perf_event_paranoid = 1\n' | \
        sudo tee /etc/sysctl.d/99-forkrun-rental.conf >/dev/null
    sudo sysctl -q -w kernel.perf_event_paranoid=1
    [ "$(cat /proc/sys/kernel/perf_event_paranoid)" = "1" ] \
        || die "kernel.perf_event_paranoid is not 1 after write"

    sudo tee /etc/security/limits.d/99-forkrun-rental.conf >/dev/null <<'EOF'
*     soft nofile 65536
*     hard nofile 65536
root  soft nofile 65536
root  hard nofile 65536
EOF
    printf 'ulimit -n 65536 2>/dev/null || true\n' | \
        sudo tee /etc/profile.d/99-forkrun-ulimit.sh >/dev/null
    ulimit -n 65536 2>/dev/null || warn "could not raise current shell nofile to 65536"
fi
echo "THP enabled: $(cat /sys/kernel/mm/transparent_hugepage/enabled)"
echo "THP shmem:   $(cat /sys/kernel/mm/transparent_hugepage/shmem_enabled)"
echo "perf_event_paranoid: $(cat /proc/sys/kernel/perf_event_paranoid)"
echo "nofile soft/hard: $(ulimit -Sn)/$(ulimit -Hn)"

# ---------------------------------------------------------------------------
# 2. Dedicated tmpfs for the repo (fresh empty mount point only).
# ---------------------------------------------------------------------------
log "tmpfs at $RAMDISK (size $RAMDISK_SIZE) and repo dir $REPO_DIR"
if [ "${MOUNT_RAMDISK:-1}" = "1" ]; then
    if ! mountpoint -q "$RAMDISK"; then
        if [ -d "$RAMDISK" ] && [ -n "$(ls -A "$RAMDISK" 2>/dev/null)" ]; then
            die "$RAMDISK exists and is non-empty; refusing to hide it with tmpfs"
        fi
        sudo mkdir -p "$RAMDISK"
        sudo mount -t tmpfs -o "size=$RAMDISK_SIZE,uid=$(id -u),gid=$(id -g),mode=0755" \
            tmpfs "$RAMDISK"
    fi
else
    warn "MOUNT_RAMDISK=0: using existing directory $RAMDISK without mounting tmpfs"
    mkdir -p "$RAMDISK"
fi
[ -w "$RAMDISK" ] || die "$RAMDISK is not writable by $(id -un)"
df -h "$RAMDISK" /dev/shm | sed 's/^/  /'

# ---------------------------------------------------------------------------
# 3. Ubuntu 24.04 packages.
# ---------------------------------------------------------------------------
log "apt packages"
sudo env DEBIAN_FRONTEND=noninteractive apt-get update
sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y \
    ca-certificates curl git tar gzip file findutils \
    build-essential gcc make \
    python3 python3-dev python3-pip python3-venv \
    python3-setuptools python3-packaging python3-wheel \
    bash-builtins numactl libnuma1 elfutils \
    tmux util-linux xxhash python3-xxhash perl \
    linux-tools-common

# perf for the running kernel: exact version package first, then fallbacks.
PERF_PKG=""
for cand in "linux-tools-$(uname -r)" linux-tools-aws linux-tools-virtual linux-tools-generic; do
    if apt-cache show "$cand" >/dev/null 2>&1; then
        if sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y "$cand"; then
            if perf --version >/dev/null 2>&1; then
                PERF_PKG="$cand"
                break
            fi
        fi
    fi
done
if [ -z "$PERF_PKG" ]; then
    # Some AWS AMIs carry an older/newer kernel than the archive meta
    # package; point /usr/local/bin/perf at an installed tools binary.
    _found_perf=$(find /usr/lib /opt -maxdepth 4 -type f -name perf -perm /111 2>/dev/null \
        | sort -V | tail -1 || true)
    if [ -n "$_found_perf" ] && [ -x "$_found_perf" ]; then
        sudo ln -sf "$_found_perf" /usr/local/bin/perf
        hash -r
        if perf --version >/dev/null 2>&1; then
            PERF_PKG="fallback:$_found_perf"
        fi
    fi
fi
if [ -z "$PERF_PKG" ]; then
    warn "perf unavailable for kernel $(uname -r); Phase 1b will record SKIPPED — PERF UNAVAILABLE"
else
    echo "perf package: $PERF_PKG ($(perf --version 2>&1 | head -1))"
fi

if ! python3 -c 'import xxhash' >/dev/null 2>&1; then
    warn "python3-xxhash import failed; installing via pip --break-system-packages"
    sudo python3 -m pip install --break-system-packages xxhash \
        || warn "xxhash python module still unavailable (runner CLI fallback applies)"
fi

# Stop Ubuntu unattended-upgrade/apt timers from firing mid-benchmark.
if command -v systemctl >/dev/null 2>&1; then
    for unit in unattended-upgrades.service apt-daily.timer apt-daily-upgrade.timer; do
        sudo systemctl disable --now "$unit" >/dev/null 2>&1 || true
    done
fi

# IMDSv2 identity (after curl is guaranteed installed), for STATUS/env record.
IMDS_TOKEN=$(curl -fsS --max-time 3 -X PUT \
    -H "X-aws-ec2-metadata-token-ttl-seconds: 600" \
    http://169.254.169.254/latest/api/token 2>/dev/null || true)
if [ -n "$IMDS_TOKEN" ]; then
    INSTANCE_ID=$(curl -fsS --max-time 3 -H "X-aws-ec2-metadata-token: $IMDS_TOKEN" \
        http://169.254.169.254/latest/meta-data/instance-id 2>/dev/null || true)
    INSTANCE_TYPE=$(curl -fsS --max-time 3 -H "X-aws-ec2-metadata-token: $IMDS_TOKEN" \
        http://169.254.169.254/latest/meta-data/instance-type 2>/dev/null || true)
    unset IMDS_TOKEN
fi

# ---------------------------------------------------------------------------
# 4. Git auth + full-history clone/switch.
# ---------------------------------------------------------------------------
log "git auth + clone $REPO_URL [$BRANCH]"
GIT_USER_NAME="${GIT_USER_NAME:-$(git config --global --get user.name 2>/dev/null || true)}"
GIT_USER_EMAIL="${GIT_USER_EMAIL:-$(git config --global --get user.email 2>/dev/null || true)}"
[ -n "$GIT_USER_NAME" ] || die "set GIT_USER_NAME (no global git user.name found)"
[ -n "$GIT_USER_EMAIL" ] || die "set GIT_USER_EMAIL (no global git user.email found)"
git config --global user.name "$GIT_USER_NAME"
git config --global user.email "$GIT_USER_EMAIL"

ASKPASS_DIR="$HOME/.config/forkrun"
mkdir -p "$ASKPASS_DIR"
chmod 700 "$ASKPASS_DIR"
(
    umask 077
    printf '%s' "$GH_TOKEN" > "$ASKPASS_DIR/gh_token"
)
chmod 600 "$ASKPASS_DIR/gh_token"
cat > "$ASKPASS_DIR/gh-askpass.sh" <<'EOF'
#!/bin/sh
case "$1" in
  *Username*) printf '%s\n' 'x-access-token' ;;
  *Password*)
    if [ -n "${GH_TOKEN:-}" ]; then
      printf '%s\n' "$GH_TOKEN"
    else
      cat "$HOME/.config/forkrun/gh_token"
    fi
    ;;
  *) exit 1 ;;
esac
EOF
chmod 700 "$ASKPASS_DIR/gh-askpass.sh"
export GIT_ASKPASS="$ASKPASS_DIR/gh-askpass.sh"
export GIT_TERMINAL_PROMPT=0
git config --global core.askpass "$ASKPASS_DIR/gh-askpass.sh"

mkdir -p "$(dirname "$REPO_DIR")"
FRESH_CLONE=0
if [ ! -d "$REPO_DIR/.git" ]; then
    if [ -e "$REPO_DIR" ]; then
        die "$REPO_DIR exists but is not a git repository"
    fi
    git clone "$REPO_URL" "$REPO_DIR"
    FRESH_CLONE=1
fi
cd "$REPO_DIR"
git fetch origin "$BRANCH"
if git show-ref --verify --quiet "refs/heads/$BRANCH"; then
    git switch "$BRANCH"
else
    git switch --create "$BRANCH" --track "origin/$BRANCH"
fi
START_SHA="$(git rev-parse HEAD)"
if [ -n "${RENTAL_START_SHA:-}" ]; then
    [ "$START_SHA" = "$RENTAL_START_SHA" ] || \
        die "HEAD $START_SHA != RENTAL_START_SHA $RENTAL_START_SHA"
fi
if git rev-parse --verify -q 'f3746867^{commit}' >/dev/null 2>&1; then
    git merge-base --is-ancestor f3746867 "$START_SHA" || \
        die "start commit $START_SHA does not descend from f3746867"
fi
if [ "$FRESH_CLONE" = "1" ]; then
    echo "fresh clone at $START_SHA ($BRANCH)"
else
    echo "existing repo at $START_SHA ($BRANCH)"
fi

# ---------------------------------------------------------------------------
# 5. Build substrate + cleanroom launcher + UDF helper.
# ---------------------------------------------------------------------------
log "build substrate"
make -f Makefile.substrate python-substrate
if ! make -f Makefile.substrate udf-lib; then
    warn "make -f Makefile.substrate udf-lib failed (non-fatal for G8 phases; full Python suite may skip UDF)"
fi
python3 -c 'import sys; sys.path.insert(0, "python"); import forkrun; print("forkrun", forkrun.__version__)'
bash ring_loadables/verify_x86_blobs.bash
if [ -n "$(git status --porcelain)" ]; then
    warn "repo worktree is dirty after build:"
    git status --short | sed 's/^/  /'
fi

# ---------------------------------------------------------------------------
# 6. Pinned FlameGraph checkout (Phase 1b).
# ---------------------------------------------------------------------------
log "FlameGraph pinned checkout"
if [ ! -d "$HOME/FlameGraph/.git" ]; then
    git clone https://github.com/brendangregg/FlameGraph.git "$HOME/FlameGraph"
fi
git -C "$HOME/FlameGraph" fetch --quiet origin || true
git -C "$HOME/FlameGraph" checkout -q "$FLAMEGRAPH_COMMIT"
[ -x "$HOME/FlameGraph/stackcollapse-perf.pl" ] && \
    [ -x "$HOME/FlameGraph/flamegraph.pl" ] || \
    die "FlameGraph scripts missing in $HOME/FlameGraph"
echo "FlameGraph: $HOME/FlameGraph @ $FLAMEGRAPH_COMMIT"

# ---------------------------------------------------------------------------
# 7. Install latest OpenCode V2 and optionally import auth/model.
# ---------------------------------------------------------------------------
log "install OpenCode"
curl -fsSL https://opencode.ai/v2/install | bash -s -- --no-modify-path
export PATH="$HOME/.opencode/bin:$PATH"
[ -x "$HOME/.opencode/bin/opencode" ] || die "opencode binary missing after install"
sudo ln -sf "$HOME/.opencode/bin/opencode" /usr/local/bin/opencode
OPENCODE_VERSION="$(opencode --version)"
echo "OpenCode: $OPENCODE_VERSION ($(command -v opencode))"

AUTH_IMPORTED=0
if [ -n "${OPENCODE_AUTH_FILE:-}" ]; then
    [ -r "$OPENCODE_AUTH_FILE" ] || die "OPENCODE_AUTH_FILE not readable: $OPENCODE_AUTH_FILE"
    opencode --standalone auth import "$OPENCODE_AUTH_FILE"
    AUTH_IMPORTED=1
elif [ -n "${OPENCODE_AUTH_JSON:-}" ]; then
    _auth_tmp=$(mktemp /tmp/opencode-auth.XXXXXX)
    chmod 600 "$_auth_tmp"
    trap 'rm -f "$_auth_tmp"' EXIT
    printf '%s' "$OPENCODE_AUTH_JSON" > "$_auth_tmp"
    opencode --standalone auth import "$_auth_tmp"
    rm -f "$_auth_tmp"
    trap - EXIT
    AUTH_IMPORTED=1
fi
if [ "$AUTH_IMPORTED" = "1" ]; then
    echo "OpenCode auth imported:"
    opencode --standalone auth list 2>&1 | head -10
fi

if [ -n "${OPENCODE_MODEL:-}" ]; then
    _cfgdir="${XDG_CONFIG_HOME:-$HOME/.config}/opencode"
    mkdir -p "$_cfgdir"
    if [ ! -e "$_cfgdir/opencode.json" ] && [ ! -e "$_cfgdir/opencode.jsonc" ]; then
        python3 - "$_cfgdir/opencode.json" "$OPENCODE_MODEL" <<'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
with open(path, "w") as fh:
    json.dump({"$schema": "https://opencode.ai/config.json", "model": model},
              fh, indent=2)
    fh.write("\n")
PY
        echo "wrote model config: $OPENCODE_MODEL -> $_cfgdir/opencode.json"
    else
        warn "existing OpenCode config found; not overwriting with OPENCODE_MODEL=$OPENCODE_MODEL"
    fi
fi

# ---------------------------------------------------------------------------
# 8. Write metadata + initial prompt (not launched; user starts OpenCode).
# ---------------------------------------------------------------------------
log "write rental metadata and initial prompt"
cat > "$ENV_FILE" <<EOF
T0_ISO=$(printf '%q' "$T0_ISO")
T0_EPOCH=$(printf '%q' "$T0_EPOCH")
INSTANCE_ID=$(printf '%q' "$INSTANCE_ID")
INSTANCE_TYPE=$(printf '%q' "$INSTANCE_TYPE")
BRANCH=$(printf '%q' "$BRANCH")
START_SHA=$(printf '%q' "$START_SHA")
REPO_DIR=$(printf '%q' "$REPO_DIR")
RAMDISK=$(printf '%q' "$RAMDISK")
PERF_PKG=$(printf '%q' "$PERF_PKG")
OPENCODE_VERSION=$(printf '%q' "$OPENCODE_VERSION")
EOF
chmod 600 "$ENV_FILE"

cat > "$PROMPT_FILE" <<EOF
You are the on-rental opencode babysitter for the forkrun G8 physical-NUMA
benchmark campaign on this AWS C7a.metal-48xl spot instance.

The environment was prepared by rental_startup.sh:
- Repo: $REPO_DIR (branch $BRANCH, start commit $START_SHA)
- Rental metadata: $ENV_FILE (T0_ISO, T0_EPOCH, instance id/type)
- Already done: Ubuntu packages, THP enabled+shmem=always,
  kernel.perf_event_paranoid=1, nofile limit 65536, Python substrate +
  cleanroom launcher built, pinned FlameGraph at $HOME/FlameGraph,
  OpenCode installed at /usr/local/bin/opencode, git push askpass configured.
- NOT yet done: STATUS.md, preflight/diag, checkpoint daemon, competitor venv +
  ML corpora pregen, Phase 0.5 spot test, manifest regen, benchmarks, profiles.

FIRST read these two files in full (note: RENTAL_PLAYBOOK.md does not exist;
RENTAL_RUNBOOK.md is the canonical protocol):
1. $G8_REL/OPENCODE_BABYSITTER.md
2. $G8_REL/RENTAL_RUNBOOK.md

Then follow OPENCODE_BABYSITTER.md exactly, starting from where the startup
script left off:
1. Validate repo state/branch/start commit; create STATUS.md using the §7
   template with T0/T0_EPOCH from $ENV_FILE; verify the already-done root
   tweaks/substrate (do not redo unless verification fails).
2. Launch the checkpoint daemon in tmux (§1 step 5) IMMEDIATELY and keep it
   running until wrap-up; checkpoint-push continuously.
3. Complete §2.3 (competitor venv + shared ML corpora pregen), §2.4
   preflight + full diag, and §3 smoke gate.
4. Run Phase 0.5 node-count spot test, regenerate the final rental manifest
   and record the diff/sha/counts in STATUS.md.
5. Execute every phase in strict priority order: Phase 1 Stage0; Phase 1b
   perf flamegraph profiles + parallel fixture prefetch; Phase 2 comparative
   core + Phase 2b pipe; Phase 3 resilience; Phase 4 competitors (time-boxed,
   droppable); Phase 5 parameter sweeps; Phase 6 owner-gated fill.
6. Keep STATUS.md current at every logical break, commit+push all evidence,
   never fabricate results, record failures, never broad-kill processes, and
   finish with wrap-up §9 when the owner stops the campaign or it completes.

Start now by reading OPENCODE_BABYSITTER.md and RENTAL_RUNBOOK.md.
EOF
chmod 600 "$PROMPT_FILE"

cat <<EOF

Startup complete.
  repo:         $REPO_DIR ($BRANCH @ $START_SHA)
  metadata:     $ENV_FILE
  prompt:       $PROMPT_FILE
  opencode:     $OPENCODE_VERSION ($(command -v opencode))
  perf:         ${PERF_PKG:-UNAVAILABLE}
  flamegraph:   $HOME/FlameGraph
  THP:          $(cat /sys/kernel/mm/transparent_hugepage/enabled)
  paranoid:     $(cat /proc/sys/kernel/perf_event_paranoid)

Manual next steps (run as $(id -un); do not run OpenCode as root):
  cd $REPO_DIR
  ulimit -n 65536
  tmux new-session -s opencode
  opencode --auto
  # Choose/connect your model (/connect, /models), then paste:
  cat $PROMPT_FILE
EOF
if [ "$AUTH_IMPORTED" = "0" ]; then
    echo
    echo "No OpenCode auth was imported (OPENCODE_AUTH_FILE/JSON unset)."
    echo "Either run /connect inside OpenCode, or fetch an auth export and run:"
    echo "  opencode --standalone auth import /path/to/opencode-auth.json"
fi
