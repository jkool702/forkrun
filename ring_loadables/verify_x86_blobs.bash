#!/usr/bin/env bash
# verify_x86_blobs.bash — G7C freshness gate for the x86 embedded payloads.
#
# For each x86 key, decode-compare (via verify_blob_freshness.bash, the
# repo decoder with checksums enforced) the payload embedded in frun.bash
# against the tracked distributable artifact in forkrun-libs/. Any
# mismatch exits non-zero. The authoritative rebuild recipe is the
# release workflow's build_variant (flags pinned there); this script is
# the cheap always-runnable half (embedded == libs), mirroring the CI
# embed job's verify step for the keys this tree carries.
set -u
cd "$(dirname "$0")/.." || exit 2
fail=0
for spec in "x86-64-v2 x86_64_v2" "x86-64-v3 x86_64_v3" "x86-64-v4 x86_64_v4"; do
    set -- $spec
    if ! bash ring_loadables/verify_blob_freshness.bash \
            "ring_loadables/forkrun-libs/forkrun_ring.$1.so" frun.bash "$2"; then
        fail=1
    fi
done
exit "$fail"
