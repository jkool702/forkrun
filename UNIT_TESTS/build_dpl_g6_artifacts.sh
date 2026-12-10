#!/bin/bash
# build_dpl_g6_artifacts.sh [outdir]
#
# WO-NUMA-DPL-G6-COMBINED-PRESSURE-RESTART-1: build the test-only artifacts
# for the combined queue+F-NUMA1 pressure restart cells FROM CURRENT SOURCES.
#
#   * Copies forkrun_ring.c / distributed_pwrite_lazy.c / headers into a
#     staging tree (the repository files are never modified; forkrun_ring.c
#     is frozen by the WO and patched ONLY in the staged copy).
#   * Patches the staged ring copy with the two G5-proven scanner
#     interlocks (queue hold before the tail fetch-add on node 0; F-NUMA1
#     hold before the scan_claim_major store of scanner-home-0), anchored to
#     the exact current lines — any drift fails the build loudly.
#   * Builds, all with -DFR_DIST_TEST_CRASHPOINTS
#     -DFR_DIST_TEST_QUEUE_HOLD -DFR_DIST_TEST_FHOLD:
#       forkrun_ring_g6.so          (Bash loadable)
#       libforkrun_python_g6.so     (Python substrate, load via $FORKRUN_LIB)
#       frun_g6.bash                (production frun.bash text with the b64
#                                    payload regenerated: this checkout's
#                                    embedded keys are x86_64_v2/v3/v4+native,
#                                    all carrying the g6 .so; production
#                                    blobs verified hook-free above)
#   * Prints G6_FRUN= / G6_BASH_SO= / G6_PY_LIB= and sha256s on stdout.
#
# Production artifacts are never written. The observer/interlock strings
# exist only in these test builds (strings-checked here against the
# production embedded blobs and the production python substrate).
set -eu

REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$(mktemp -d /tmp/opencode/g6-build.XXXXXX)}"
mkdir -p "$OUT/stage/python/forkrun" "$OUT/stage/ring_loadables"
STAGE="$OUT/stage"

cp "$REPO/forkrun_ring.c" "$REPO/distributed_pwrite_lazy.c" \
   "$REPO/forkrun_substrate.h" "$STAGE/"
cp "$REPO/ring_loadables/forkrun_plugin.h" "$STAGE/ring_loadables/"
cp "$REPO/python/forkrun/_shim.c" "$STAGE/python/forkrun/"
cp "$REPO/substratestubs.c" "$STAGE/"

# --- patch ONLY the staged ring copy (G5 bp/f1 interlock mechanisms) -------
python3 - "$STAGE/forkrun_ring.c" <<'PYEOF'
import sys
path = sys.argv[1]
src = open(path).read()

queue_anchor = ("      uint64_t claim_idx =\n"
                "          __atomic_fetch_add(&t_state->chunk_queue_tail, 1, __ATOMIC_SEQ_CST);")
queue_gate = """#ifdef FR_DIST_TEST_QUEUE_HOLD
      {   /* G6 test-only staged-copy interlock (bp mechanism): hold before
             the original tail fetch-add when stealing/claiming node 0.
             No locks held; spins on $FR_TEST_QHOLD_DIR/RELEASE. */
          const char *_qh_arm = getenv("FR_TEST_QHOLD_ARM");
          const char *_qh_dir = getenv("FR_TEST_QHOLD_DIR");
          if (_qh_arm && _qh_arm[0] == '1' && _qh_dir && _qh_dir[0] &&
              (int)(t_state - state) == 0) {
              char _arm[1024], _rel[1024], _held[1024];
              snprintf(_arm, sizeof(_arm), "%s/ARM", _qh_dir);
              snprintf(_rel, sizeof(_rel), "%s/RELEASE", _qh_dir);
              snprintf(_held, sizeof(_held), "%s/HELD.%d.%ld", _qh_dir,
                       (int)getpid(), (long)syscall(SYS_gettid));
              if (access(_arm, F_OK) == 0 && access(_rel, F_OK) != 0) {
                  FILE *_hf = fopen(_held, "w");
                  if (_hf) { fprintf(_hf, "pid=%d tid=%ld node=0 safe_point=before_tail_advance\\n",
                                     (int)getpid(), (long)syscall(SYS_gettid)); fclose(_hf); }
                  int _spin = 0; FILE *_rf = NULL;
                  while ((_rf = fopen(_rel, "r")) == NULL) {
                      struct timespec _ts = {0, 1000000}; nanosleep(&_ts, NULL);
                      if (++_spin > 180000) break;  /* ~180 s controller-failure cap */
                  }
                  if (_rf) fclose(_rf);
              }
          }
      }
#endif
"""
f_anchor = ("      atomic_store_relaxed(&state[my_node_id].scan_claim_major,\n"
            "                           current_major);")
f_gate = """#ifdef FR_DIST_TEST_FHOLD
      if (is_numa && my_node_id == 0) {
          /* G6 test-only staged-copy interlock (f1 mechanism): hold before
             the original scan_claim_major store. No locks held here; the
             chunk's tail claim + evfd write already happened, so queue
             tails keep advancing via thief scanners while held. */
          const char *_fh_arm = getenv("FR_TEST_FHOLD_ARM");
          const char *_fh_dir = getenv("FR_TEST_FHOLD_DIR");
          if (_fh_arm && _fh_arm[0] == '1' && _fh_dir && _fh_dir[0]) {
              char _arm[1024], _rel[1024], _held[1024];
              snprintf(_arm, sizeof(_arm), "%s/ARM", _fh_dir);
              snprintf(_rel, sizeof(_rel), "%s/RELEASE", _fh_dir);
              snprintf(_held, sizeof(_held), "%s/HELD.%d.%ld", _fh_dir,
                       (int)getpid(), (long)syscall(SYS_gettid));
              if (access(_arm, F_OK) == 0 && access(_rel, F_OK) != 0) {
                  FILE *_hf = fopen(_held, "w");
                  if (_hf) { fprintf(_hf, "pid=%d tid=%ld home_node=0 steal_target=%d claim_idx=%llu current_major=%llu safe_point=before_scan_claim_major_store\\n",
                                     (int)getpid(), (long)syscall(SYS_gettid), steal_target,
                                     (unsigned long long)claim_idx,
                                     (unsigned long long)current_major); fclose(_hf); }
                  int _spin = 0; FILE *_rf = NULL;
                  while ((_rf = fopen(_rel, "r")) == NULL) {
                      struct timespec _ts = {0, 1000000}; nanosleep(&_ts, NULL);
                      if (++_spin > 180000) break;  /* ~180 s controller-failure cap */
                  }
                  if (_rf) fclose(_rf);
              }
          }
      }
#endif
"""

for name, anchor, gate in (("queue", queue_anchor, queue_gate),
                           ("fnuma1", f_anchor, f_gate)):
    n = src.count(anchor)
    if n != 1:
        sys.stderr.write("G6-BUILD-FAIL: %s anchor count=%d (expected 1)\n" % (name, n))
        sys.exit(97)
    src = src.replace(anchor, gate + anchor)
open(path, "w").write(src)
print("G6-PATCH-OK queue+fnuma1 interlocks applied to staged copy")
PYEOF

# --- build test artifacts ----------------------------------------------------
INC="-I/usr/include/bash -I/usr/include/bash/include -I/usr/include/bash/builtins"
DEFS="-DSHELL -DHAVE_CONFIG_H -DFR_DIST_TEST_CRASHPOINTS -DFR_DIST_TEST_QUEUE_HOLD -DFR_DIST_TEST_FHOLD"
CFLAGS_G6="-O1 -g -fPIC -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -ffile-prefix-map=$STAGE=."

gcc $CFLAGS_G6 $DEFS $INC -shared -o "$OUT/forkrun_ring_g6.so" \
    "$STAGE/forkrun_ring.c" -pthread
gcc $CFLAGS_G6 $DEFS $INC -c "$STAGE/python/forkrun/_shim.c" -o "$OUT/_shim_g6.o"
gcc $CFLAGS_G6 -c "$STAGE/substratestubs.c" -o "$OUT/_stubs_g6.o"
gcc -shared -o "$OUT/libforkrun_python_g6.so" "$OUT/_shim_g6.o" "$OUT/_stubs_g6.o" \
    -Wl,--no-undefined -ldl -lrt -Wl,--build-id=none

# frun copy: production text, payload region regenerated with the repo's
# own encoder (extracted with the exact-`}` method the freshness verifier
# uses). G7C correction of the G6 diagnosis: update_frun_base64.bash's
# extractor is fine (162 lines, identical); the corrupt `0 42` header
# came from encoding SYMLINKED staging files — `stat -c %s` on a symlink
# reports the target-path length, not the file size. The updater now
# dereferences (readlink -f); this builder encodes the regular file
# directly, which was always correct.
(
    set +u  # the b64 codec functions from frun.bash are not nounset-clean
    . <( { capture=false; while IFS= read -r line; do
           case "$line" in
             *'_forkrun_file_to_base64() {'*|*'_forkrun_base64_to_file() {'*) capture=true;;
           esac
           $capture && printf '%s\n' "$line"
           $capture && [[ "$line" == '}' ]] && capture=false
         done; } <"$REPO/frun.bash" )
    _enc="$(_forkrun_file_to_base64 "$OUT/forkrun_ring_g6.so")"
    [[ -n "$_enc" ]] || { echo "G6-BUILD-FAIL: encoder produced nothing" >&2; exit 99; }
    {
        while IFS= read -r _line; do
            echo "$_line"
            [[ "$_line" == *'# <@@@@@< _BASE64_START_ >@@@@@> #'* ]] && break
        done <"$REPO/frun.bash"
        echo '# G6 test copy: payload regenerated from forkrun_ring_g6.so (WO-NUMA-DPL-G6).'
        echo 'declare -A b64=()'
        for _k in x86_64_v2 x86_64_v3 x86_64_v4 native; do
            while IFS= read -r -N 32768 _chunk || [[ -n ${_chunk} ]]; do
                [[ -n ${_chunk} ]] || continue
                printf 'b64[%q]+=%q\n' "${_k}" "${_chunk}"
            done < <(printf '%s' "${_enc}")
        done
        echo '# <@@@@@< _BASE64_END_ >@@@@@> #'
        _past=false
        while IFS= read -r _line || [[ -n ${_line} ]]; do
            if ! $_past; then
                [[ "${_line}" == *'# <@@@@@< _BASE64_END_ >@@@@@> #'* ]] && _past=true
                continue
            fi
            echo "$_line"
        done <"$REPO/frun.bash"
    } >"$OUT/frun_g6.bash"
) || exit 99
chmod +x "$OUT/frun_g6.bash"

# --- separation checks: hooks only in test builds -----------------------------
for f in "$OUT/forkrun_ring_g6.so" "$OUT/libforkrun_python_g6.so"; do
    strings "$f" | grep -q "FR_DIST_TEST_ADMISSION_TRACE" \
        || { echo "G6-BUILD-FAIL: observer string missing in $f" >&2; exit 98; }
    strings "$f" | grep -q "FR_TEST_QHOLD_ARM" \
        || { echo "G6-BUILD-FAIL: qhold string missing in $f" >&2; exit 98; }
done
if strings "$REPO/python/forkrun/libforkrun_python.so" 2>/dev/null | grep -q "FR_DIST_TEST_ADMISSION_TRACE"; then
    echo "G6-BUILD-FAIL: observer string in production python substrate" >&2; exit 99
fi
( set +u; . <( { capture=false; while IFS= read -r line; do
      case "$line" in
        *'_forkrun_file_to_base64() {'*|*'_forkrun_base64_to_file() {'*) capture=true;;
      esac
      $capture && printf '%s\n' "$line"
      $capture && [[ "$line" == '}' ]] && capture=false
    done; } <"$REPO/frun.bash" )
  unset b64; declare -A b64=()
  eval "$(awk '/_BASE64_START_/{f=1;next} /_forkrun_bootstrap_setup/{f=0} f' "$REPO/frun.bash")"
  _forkrun_base64_to_file <<<"${b64[x86_64_v4]}" "$OUT/_prod_v4.so" 2>/dev/null
  if strings "$OUT/_prod_v4.so" | grep -q "FR_DIST_TEST_ADMISSION_TRACE"; then
      echo "G6-BUILD-FAIL: observer string in production embedded blob" >&2; exit 99
  fi
  # the copy's x86_64_v4 payload decodes to the g6 test .so byte-for-byte
  eval "$(awk '/_BASE64_START_/{f=1;next} /_forkrun_bootstrap_setup/{f=0} f' "$OUT/frun_g6.bash")"
  _forkrun_base64_to_file <<<"${b64[x86_64_v4]}" "$OUT/_copy_v4.so" 2>/dev/null
  cmp -s "$OUT/_copy_v4.so" "$OUT/forkrun_ring_g6.so" \
      || { echo "G6-BUILD-FAIL: copy x86_64_v4 blob differs from g6 .so" >&2; exit 99; }
) || exit 99

cmp -s "$OUT/frun_g6.bash" "$REPO/frun.bash" && {
    echo "G6-BUILD-FAIL: frun_g6.bash identical to production (b64 swap did not run)" >&2; exit 99; }
sha256sum "$OUT/forkrun_ring_g6.so" "$OUT/libforkrun_python_g6.so" "$OUT/frun_g6.bash"
echo "G6_FRUN=$OUT/frun_g6.bash"
echo "G6_BASH_SO=$OUT/forkrun_ring_g6.so"
echo "G6_PY_LIB=$OUT/libforkrun_python_g6.so"
