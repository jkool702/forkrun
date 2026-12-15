#!/usr/bin/env bash
# ubuntu24_smoke.sh -- Ubuntu 24.04 container build+smoke (Tier 1).
#
# The rental OS is Ubuntu 24.04; this dev host is Fedora. Build the
# Python substrate from scratch inside an ubuntu:24.04 container and
# run one small exact map() cell, so a toolchain/glibc surprise is
# found HERE, not in rental hour 1. Exit 77 = cannot run (no
# container runtime / no network to pull image) -- recorded, not faked.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
ENGINE=""
command -v podman >/dev/null 2>&1 && ENGINE=podman
[ -z "$ENGINE" ] && command -v docker >/dev/null 2>&1 && ENGINE=docker
if [ -z "$ENGINE" ]; then
    echo "SKIP: no podman/docker available"; exit 77
fi
if ! timeout 600 "$ENGINE" pull ubuntu:24.04 >/dev/null 2>&1; then
    echo "SKIP: cannot pull ubuntu:24.04 (network?)"; exit 77
fi
echo "engine=$ENGINE repo=$REPO"
# UBUNTU24_SUITE must be passed INTO the container explicitly -- the
# first long-validation run silently re-ran the smoke because the
# host env var never crossed the container boundary (prep-2 finding).
SUITE_ENV=()
[ "${UBUNTU24_SUITE:-0}" = "1" ] && SUITE_ENV=(-e UBUNTU24_SUITE=1)
timeout 7200 "$ENGINE" run --rm "${SUITE_ENV[@]}" \
    -v "$REPO:/src:ro" -w /tmp \
    ubuntu:24.04 bash -euo pipefail -c '
cp -a /src /tmp/repo && cd /tmp/repo
# Purge per-interpreter artifacts copied from the host tree: a stale
# _fr_udf.cpython-314 .so makes udf-lib consider itself built, and the
# resulting 312-named helper carries a 3.14 stamp the version barrier
# rightly refuses (B4 provenance: 8 stage0/UDF-route failures from
# this alone). B5 showed the deeper copy: root fr_udf.o (compiled
# against host Python.h) is linked into the new .so by the make
# timestamp logic. Purge both layers. Fresh rental clones have
# neither file; a copied dev tree has both. Belt and braces, cheap.
rm -f python/forkrun/_fr_udf*.so ./*.o
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq gcc make python3 python3-dev git bash-builtins python3-setuptools python3-packaging python3-pip python3-wheel >/dev/null
# (setuptools/packaging/pip/wheel: provenance -- B3/B4 suite runs failed
# the packaging family with ModuleNotFoundError in bare ubuntu:24.04
# python3: setup.py needs setuptools.command.bdist_wheel, which Ubuntu
# ships in python3-wheel. The rental babysitter needs the same set.)
# (bash-builtins is the Ubuntu package carrying bash headers -- the
# Makefile.substrate error message names it; libbash-dev does not
# exist on 24.04. Verified by running this smoke.)
make -f Makefile.substrate python-substrate >>/tmp/build.log 2>&1 || { tail -30 /tmp/build.log; exit 1; }
# udf-lib: per-minor UDF helper (_fr_udf<EXT_SUFFIX>.so). python-substrate
# alone leaves helper_path()==None -> cleanroom UDF route tests fail
# (B3 provenance). Harmless for the smoke; required for the suite.
make -f Makefile.substrate udf-lib >>/tmp/build.log 2>&1 || { tail -30 /tmp/build.log; exit 1; }
if [ "${UBUNTU24_SUITE:-0}" = "1" ]; then
  echo "running full python suite in ubuntu:24.04 (prep-2 long validation)"
  cd /tmp/repo/python && timeout 5400 python3 -m unittest discover -s tests -p "test_*.py" 2>&1 | tail -n 300
  exit ${PIPESTATUS[0]}
fi
python3 - <<PYEOF
import sys, os
sys.path.insert(0, "python")
import forkrun
src = "/tmp/smoke.bin"
rec = b"hello world 01\n"
with open(src, "wb") as f:
    f.write(rec * 100000)
out = forkrun.map(lambda b: b.data, src, workers=4)
got = b"".join(bytes(x) for x in out)
assert got == rec * 100000, f"mismatch {len(got)}"
print("UBUNTU24_SMOKE_OK exact 1600000 bytes")
PYEOF
'
rc=$?
[ "$rc" = 0 ] && echo "UBUNTU24_SMOKE PASS" || echo "UBUNTU24_SMOKE FAIL rc=$rc"
exit "$rc"
