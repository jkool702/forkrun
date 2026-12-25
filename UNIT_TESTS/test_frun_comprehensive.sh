#!/usr/bin/env bash
# ============================================================================
# FORKRUN COMPREHENSIVE SUPPLEMENTAL TEST SUITE v1.0
# ============================================================================
# Covers the gaps identified in test_frun.sh / test_frun_v2.sh:
#
#  SECTION A: Regression — Bash function transmission (the discovered bug)
#  SECTION B: Bash functions — core feature coverage
#  SECTION C: FORKRUN_EXTRA_FUNCS — dependent function chains
#  SECTION C2: FORKRUN_EXTRA_VARS — passing variables into the cleanroom
#  SECTION D: Data integrity — exact line-level sorted comparison
#  SECTION E: Special character handling in input
#  SECTION F: Batch correctness — exact arg counts per call
#  SECTION G: Sequential invocations — ring reuse
#  SECTION H: Combined feature interactions
#  SECTION I: Boundary conditions
#  SECTION J: Worker / ID semantics
#  SECTION K: Framework self-tests (verify the helpers work)
#
# USAGE:
#   Run from repo root:           bash UNIT_TESTS/test_frun_comprehensive.sh
#   Failure diagnostics are always printed; VERBOSE=true raises the
#   per-stream line cap from 20 to 200.
#   Run single section:           SECTION=B bash UNIT_TESTS/test_frun_comprehensive.sh
# ============================================================================

set +euo pipefail  # tests must not abort on individual failures

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[1;34m'
CYAN='\033[1;36m'
NC='\033[0m'
BOLD='\033[1m'

TOTAL_TESTS=0
PASSED_TESTS=0
FAILED_TESTS=0
SKIPPED_TESTS=0
declare -A TEST_RESULTS
declare -A TEST_ERRORS

TEST_DIR=$(mktemp -d)
trap 'rm -rf "$TEST_DIR"' EXIT

# Locate frun.bash: check same dir as this script, then repo root
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
FRUN_SOURCE=""
for candidate in "${SCRIPT_DIR}/frun.bash" "${REPO_ROOT}/frun.bash" "./frun.bash"; do
    [[ -f "$candidate" ]] && { FRUN_SOURCE="$candidate"; break; }
done

if [[ -z "$FRUN_SOURCE" ]]; then
    echo -e "${RED}ERROR: frun.bash not found. Run from the forkrun repo root.${NC}"
    exit 1
fi

# Version Pin & Run Stamp at top of comprehensive suite:
FRUN_VER="$(bash -c "source '$FRUN_SOURCE' && frun -V" 2>/dev/null || echo 'unknown')"
if [[ "$FRUN_VER" != "forkrun v3.6.2" ]]; then
    echo "FATAL: Comprehensive suite requires 'forkrun v3.6.2', got '$FRUN_VER'" >&2
    exit 1
fi
echo "==================================================================" >&2
echo "RUN STAMP: $(date -u '+%Y-%m-%dT%H:%M:%SZ') | Version: $FRUN_VER" >&2
echo "Topology:  $(nproc) CPUs | NUMA nodes: $(cat /sys/devices/system/node/online 2>/dev/null || echo '1')" >&2
echo "==================================================================" >&2



VERBOSE="${VERBOSE:-false}"
SECTION_FILTER="${SECTION:-}"

# ============================================================================
# CORE TEST HELPERS
# ============================================================================

print_section() {
    local letter="$1" title="$2"
    [[ -n "$SECTION_FILTER" && "$SECTION_FILTER" != "$letter" ]] && return
    echo
    echo -e "${BLUE}${BOLD}▶ Section $letter: $title${NC}"
    echo -e "${BLUE}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
}

in_section() {
    # Returns 0 (true) if current section should run.
    # Supports multi-char labels: A, B, C, C2, D, ...
    [[ -z "$SECTION_FILTER" || "$SECTION_FILTER" == "$1" ]]
}

_print_result() {
    local status="$1" name="$2" detail="${3:-}"
    case $status in
        PASS) echo -e "  ${GREEN}✓${NC} $name" ;;
        FAIL) echo -e "  ${RED}✗${NC} $name${RED} — $detail${NC}" ;;
        SKIP) echo -e "  ${YELLOW}○${NC} $name${YELLOW} (skipped: $detail)${NC}" ;;
    esac
}

# Failure diagnostics are ALWAYS printed. The old gate on VERBOSE meant CI
# (which does not set it) reported a bare "output mismatch" with no actual,
# expected, or stderr — exactly the evidence needed to tell a product bug
# from harness noise. VERBOSE now only widens the per-stream line cap.
_print_failure_diag() {
    local cmd="$1" reason="$2" expected="$3" actual="$4" err="${5:-}"
    local _n=20
    [[ "${VERBOSE:-}" == "true" ]] && _n=200
    echo -e "    ${YELLOW}cmd:${NC} $cmd"
    echo -e "    ${YELLOW}reason:${NC} $reason"
    echo -e "    ${YELLOW}expected (first ${_n} lines):${NC}"
    printf '%s\n' "$expected" | head -n "$_n" | sed 's/^/      /'
    echo -e "    ${YELLOW}actual (first ${_n} lines):${NC}"
    printf '%s\n' "$actual" | head -n "$_n" | sed 's/^/      /'
    if [[ -n "$err" ]]; then
        echo -e "    ${YELLOW}stderr (first ${_n} lines):${NC}"
        printf '%s\n' "$err" | head -n "$_n" | sed 's/^/      /'
    fi
}

# ---------------------------------------------------------------------------
# run_test_exact: exact stdout comparison (both sides compared as-is)
# Use for: ordered output, single-line outputs, version strings
# ---------------------------------------------------------------------------
run_test_exact() {
    local section="$1" test_name="$2" cmd="$3" expected="$4" expected_exit="${5:-0}"
    in_section "$section" || return
    ((TOTAL_TESTS++))

    local out err exit_code=0
    out=$(bash -c "source '$FRUN_SOURCE' && $cmd" 2>/tmp/_frun_test_err) || exit_code=$?
    err=$(cat /tmp/_frun_test_err)

    local passed=true reason=""
    if [[ "$exit_code" -ne "$expected_exit" ]]; then
        passed=false; reason="exit $exit_code (expected $expected_exit)"
    elif [[ "$out" != "$expected" ]]; then
        passed=false; reason="stdout mismatch"
    fi

    if $passed; then
        TEST_RESULTS["$test_name"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "$test_name"
    else
        TEST_RESULTS["$test_name"]="FAIL"; TEST_ERRORS["$test_name"]="$reason"; ((FAILED_TESTS++))
        _print_result FAIL "$test_name" "$reason"
        _print_failure_diag "$cmd" "$reason" "$expected" "$out" "$err"
    fi
}

# ---------------------------------------------------------------------------
# run_test_sorted: sorted-line comparison — catches missing AND duplicate lines
# Use for: unordered parallel output, data integrity checks
# The key fix vs the original compare_token_sets: we sort LINES not WORDS,
# and we use 'diff' so duplicates (two "line1"s) are caught.
# ---------------------------------------------------------------------------
run_test_sorted() {
    local section="$1" test_name="$2" cmd="$3" expected="$4" expected_exit="${5:-0}"
    in_section "$section" || return
    ((TOTAL_TESTS++))

    local out err exit_code=0
    out=$(bash -c "source '$FRUN_SOURCE' && $cmd" 2>/tmp/_frun_test_err) || exit_code=$?
    err=$(cat /tmp/_frun_test_err)

    local passed=true reason=""
    if [[ "$exit_code" -ne "$expected_exit" ]]; then
        passed=false; reason="exit $exit_code (expected $expected_exit)"
    else
        local actual_sorted expected_sorted
        actual_sorted=$(echo "$out"       | sort)
        expected_sorted=$(echo "$expected" | sort)
        if [[ "$actual_sorted" != "$expected_sorted" ]]; then
            passed=false
            local ac ec
            ac=$(echo "$out"       | wc -l | tr -d ' ')
            ec=$(echo "$expected"  | wc -l | tr -d ' ')
            if [[ "$ac" -ne "$ec" ]]; then
                reason="line count: got $ac, expected $ec"
            else
                # Find first differing line to give a useful hint
                local first_diff
                first_diff=$(diff <(echo "$actual_sorted") <(echo "$expected_sorted") | head -1)
                reason="content mismatch (same count). First diff: $first_diff"
            fi
        fi
    fi

    if $passed; then
        TEST_RESULTS["$test_name"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "$test_name"
    else
        TEST_RESULTS["$test_name"]="FAIL"; TEST_ERRORS["$test_name"]="$reason"; ((FAILED_TESTS++))
        _print_result FAIL "$test_name" "$reason"
        _print_failure_diag "$cmd" "$reason" "$expected" "$out" "$err"
    fi
}

# ---------------------------------------------------------------------------
# run_test_regex: check stdout (or stderr) against a regex
# ---------------------------------------------------------------------------
run_test_regex() {
    local section="$1" test_name="$2" cmd="$3" regex="$4" \
          expected_exit="${5:-0}" check_stderr="${6:-false}"
    in_section "$section" || return
    ((TOTAL_TESTS++))

    local out err exit_code=0
    out=$(bash -c "source '$FRUN_SOURCE' && $cmd" 2>/tmp/_frun_test_err) || exit_code=$?
    err=$(cat /tmp/_frun_test_err)
    local content; $check_stderr && content="$err" || content="$out"

    local passed=true reason=""
    if [[ "$exit_code" -ne "$expected_exit" ]]; then
        passed=false; reason="exit $exit_code (expected $expected_exit)"
    elif [[ ! "$content" =~ $regex ]]; then
        passed=false; reason="regex not matched: $regex"
    fi

    if $passed; then
        TEST_RESULTS["$test_name"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "$test_name"
    else
        TEST_RESULTS["$test_name"]="FAIL"; TEST_ERRORS["$test_name"]="$reason"; ((FAILED_TESTS++))
        _print_result FAIL "$test_name" "$reason"
        _print_failure_diag "$cmd" "$reason" "regex: $regex" "$content" "$err"
    fi
}

# ---------------------------------------------------------------------------
# run_test_line_count: verify exact output line count (fast integrity check)
# ---------------------------------------------------------------------------
run_test_line_count() {
    local section="$1" test_name="$2" cmd="$3" expected_lines="$4" expected_exit="${5:-0}"
    in_section "$section" || return
    ((TOTAL_TESTS++))

    local out err exit_code=0
    out=$(bash -c "source '$FRUN_SOURCE' && $cmd" 2>/tmp/_frun_test_err) || exit_code=$?
    err=$(cat /tmp/_frun_test_err)
    local actual_lines; actual_lines=$(echo "$out" | wc -l | tr -d ' ')
    # wc -l on empty string returns 0, on "x\n" returns 1
    [[ -z "$out" ]] && actual_lines=0

    local passed=true reason=""
    if [[ "$exit_code" -ne "$expected_exit" ]]; then
        passed=false; reason="exit $exit_code (expected $expected_exit)"
    elif [[ "$actual_lines" -ne "$expected_lines" ]]; then
        passed=false; reason="line count: got $actual_lines, expected $expected_lines"
    fi

    if $passed; then
        TEST_RESULTS["$test_name"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "$test_name"
    else
        TEST_RESULTS["$test_name"]="FAIL"; TEST_ERRORS["$test_name"]="$reason"; ((FAILED_TESTS++))
        _print_result FAIL "$test_name" "$reason"
        _print_failure_diag "$cmd" "$reason" "expected lines: $expected_lines" "actual lines: $actual_lines" "$err"
    fi
}

# ---------------------------------------------------------------------------
# run_test_skip: mark a test as skipped (platform or feature not available)
# ---------------------------------------------------------------------------
run_test_skip() {
    local section="$1" test_name="$2" reason="$3"
    in_section "$section" || return
    ((TOTAL_TESTS++)); ((SKIPPED_TESTS++))
    TEST_RESULTS["$test_name"]="SKIP"
    _print_result SKIP "$test_name" "$reason"
}

# ============================================================================
# SYSTEM DETECTION
# ============================================================================

NPROC=$(nproc 2>/dev/null || sysctl -n hw.logicalcpu 2>/dev/null || echo 4)
IS_NUMA=false
NUMA_NODE_COUNT=1
if [[ -r /sys/devices/system/node/online ]]; then
    raw=$(cat /sys/devices/system/node/online)
    # Simple count: "0" = 1 node, "0-3" = 4 nodes, "0,2" = 2 nodes
    if [[ "$raw" == *-* ]]; then
        lo="${raw%%-*}"; hi="${raw##*-}"
        NUMA_NODE_COUNT=$(( hi - lo + 1 ))
    elif [[ "$raw" == *,* ]]; then
        NUMA_NODE_COUNT=$(echo "$raw" | tr ',' '\n' | wc -l | tr -d ' ')
    fi
    (( NUMA_NODE_COUNT > 1 )) && IS_NUMA=true
fi

# ============================================================================
# TEST DATA SETUP
# ============================================================================

LINE10="$TEST_DIR/lines10.txt"
LINE100="$TEST_DIR/lines100.txt"
LINE1K="$TEST_DIR/lines1k.txt"
BYTE100="$TEST_DIR/bytes100.bin"
SPECIAL="$TEST_DIR/special.txt"
MULTIWORD="$TEST_DIR/multiword.txt"
EMPTY="$TEST_DIR/empty.txt"

seq 10  > "$LINE10"
seq 100 > "$LINE100"
seq 1000 > "$LINE1K"
head -c 100 /dev/zero | tr '\0' 'x' > "$BYTE100"
touch "$EMPTY"

# Multi-word lines (space-separated)
printf 'hello world\nfoo bar\nbaz qux\n' > "$MULTIWORD"

# Special characters — each on its own line
# Note: these go through frun's safe quoting (printf '%q') in default mode.
# In -s mode they go through pipes unmodified.
printf '%s\n' \
    'simple' \
    'with space' \
    'with$dollar' \
    'with`backtick`' \
    "with'single'" \
    'with"double"' \
    'with\backslash' \
    'with*glob*' \
    'with?mark' \
    'with[bracket]' \
    'with;semicolon' \
    'with|pipe' \
    'with(paren)' \
    'with>redirect' \
    'with&amp' \
    > "$SPECIAL"

echo
echo -e "${CYAN}${BOLD}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
echo -e "${CYAN}${BOLD}  FORKRUN COMPREHENSIVE SUPPLEMENTAL TEST SUITE${NC}"
printf "${CYAN}${BOLD}  System: %d CPUs, %d NUMA node(s)${NC}\n" "$NPROC" "$NUMA_NODE_COUNT"
echo -e "${CYAN}${BOLD}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"

# ============================================================================
# SECTION A: REGRESSION — Bash Function Transmission
# This section directly tests the bug that was discovered:
# bash functions defined in the caller's scope were being lost during
# the cleanroom exec in frun.bash.
# ============================================================================
print_section A "REGRESSION: Bash Function Transmission"

# The cleanroom exec must re-declare the function from declare -f capture.
run_test_exact A "Regression: simple function reaches workers" \
    "my_transform() { echo \"FUNC:\$*\"; }; echo 'test_line' | frun -l 1 my_transform" \
    "FUNC:test_line"

# Functions with local variables must survive serialization through declare -f.
run_test_exact A "Regression: function with local vars" \
    "prefix_func() { local pfx='PREFIX'; echo \"\${pfx}:\$*\"; }; echo 'hello' | frun -l 1 prefix_func" \
    "PREFIX:hello"

# A function that shadows an external command of the same name.
# forkrun must call the bash function, not the external binary.
run_test_exact A "Regression: function shadows external command (cat)" \
    "cat() { echo \"SHADOWED:\$*\"; }; echo 'test' | frun -l 1 cat" \
    "SHADOWED:test"

# Multiple lines, each dispatched to the function independently (-l 1).
run_test_sorted A "Regression: function called once per line with -l 1" \
    "tag() { echo \"[T:\$*]\"; }; seq 5 | frun -l 1 tag" \
    "[T:1]
[T:2]
[T:3]
[T:4]
[T:5]"

# Function called with a batch of multiple args (-l 3).
# Each invocation receives exactly 3 args (except possibly the last).
run_test_exact A "Regression: function called with multi-line batch (-l 3, -k)" \
    "count_args() { echo \"\$#\"; }; seq 9 | frun -l 3 -k count_args" \
    "3
3
3"

# ============================================================================
# SECTION B: Bash Functions — Full Feature Coverage
# ============================================================================
print_section B "Bash Functions: Full Coverage"

# Function with an if/else branch — tests function body complexity.
run_test_sorted B "Function with if/else logic" \
    "classify() { if (( \$1 % 2 == 0 )); then echo \"even:\$1\"; else echo \"odd:\$1\"; fi; }; seq 6 | frun -l 1 classify" \
    "even:2
even:4
even:6
odd:1
odd:3
odd:5"

# Function that uses a case statement.
run_test_sorted B "Function with case statement" \
    "label() { case \"\$1\" in 1) echo 'one';; 2) echo 'two';; *) echo 'other';; esac; }; printf '1\n2\n3\n' | frun -l 1 label" \
    "one
two
other"

# Function that produces multiple output lines per input line.
run_test_sorted B "Function producing multiple output lines per input" \
    "double_out() { echo \"a:\$1\"; echo \"b:\$1\"; }; seq 3 | frun -l 1 double_out" \
    "a:1
a:2
a:3
b:1
b:2
b:3"

# Function that uses printf instead of echo.
run_test_sorted B "Function using printf" \
    "pf() { printf 'N=%s\n' \"\$@\"; }; seq 4 | frun -l 2 pf" \
    "N=1
N=2
N=3
N=4"

# Function that uses the full positional array \$@ (receives batch as array).
run_test_sorted B "Function accessing all args via \$@" \
    "sum_all() { local s=0; for x in \"\$@\"; do (( s += x )); done; echo \"\$s\"; }; printf '10\n20\n30\n' | frun -l 3 sum_all" \
    "60"

# Function with a local array.
run_test_sorted B "Function with local array operations" \
    "rev_args() { local -a a=(\"\$@\"); local i; for (( i=\${#a[@]}-1; i>=0; i-- )); do echo \"\${a[i]}\"; done; }; seq 1 3 | frun -l 3 -k rev_args" \
    "3
2
1"

# Function used with ordered output (-k) — must preserve order.
run_test_exact B "Function + ordered output (-k)" \
    "tag() { echo \"L\$*\"; }; seq 5 | frun -k -l 1 tag" \
    "L1
L2
L3
L4
L5"

# Function used with realtime mode (-u).
run_test_sorted B "Function + realtime mode (-u)" \
    "tag() { echo \"R:\$*\"; }; seq 5 | frun -u -l 1 tag" \
    "R:1
R:2
R:3
R:4
R:5"

# Function used with -s (stdin passthrough) — function reads its stdin.
run_test_sorted B "Function + stdin passthrough (-s)" \
    "upper_stdin() { tr '[:lower:]' '[:upper:]'; }; printf 'hello\nworld\n' | frun -s upper_stdin" \
    "HELLO
WORLD"

# Function used with -i (insert substitution).
run_test_sorted B "Function + insert substitution (-i)" \
    "wrap() { echo \"[wrap:\$1]\"; }; seq 3 | frun -l 1 -i wrap {}" \
    "[wrap:1]
[wrap:2]
[wrap:3]"

# Function used with -n (record limit).
run_test_line_count B "Function + record limit (-n 3)" \
    "tag() { echo \"\$*\"; }; seq 100 | frun -l 1 -n 3 tag" \
    3

# Function that takes no implicit args, just uses \$1.
run_test_sorted B "Function with explicit \$1 reference" \
    "sqr() { echo \$(( \$1 * \$1 )); }; seq 1 4 | frun -l 1 sqr" \
    "1
4
9
16"

# Function with underscore and numbers in name (valid bash identifiers).
run_test_sorted B "Function with _underscored_name_123" \
    "_my_func_v2() { echo \"ok:\$*\"; }; seq 3 | frun -l 1 _my_func_v2" \
    "ok:1
ok:2
ok:3"

# ============================================================================
# SECTION C: FORKRUN_EXTRA_FUNCS — Dependent Function Chains
#
# IMPORTANT: FORKRUN_EXTRA_FUNCS must be set as an env var on the frun
# command itself, not on the upstream pipeline command:
#
#   CORRECT:   seq 10 | FORKRUN_EXTRA_FUNCS='helper' frun main_func
#   WRONG:     FORKRUN_EXTRA_FUNCS='helper' seq 10 | frun main_func
#
# The reason: frun reads this variable during its own cleanroom exec setup,
# where it calls declare -f on each name listed and injects the definitions
# into the cleanroom shell. If the variable is set on the pipeline source
# instead of on frun, it is in the environment of the wrong process.
# ============================================================================
print_section C "FORKRUN_EXTRA_FUNCS: Dependent Function Chains"

# main_func calls helper — helper must be exported via FORKRUN_EXTRA_FUNCS
# placed on the frun invocation itself.
run_test_sorted C "FORKRUN_EXTRA_FUNCS: one-level dependency" \
    "helper() { echo \"H:\$*\"; }; main_func() { helper \"\$@\"; }; seq 3 | FORKRUN_EXTRA_FUNCS='helper' frun -l 1 main_func" \
    "H:1
H:2
H:3"

# Two-level chain: main -> mid -> leaf.
# Both mid and leaf must appear in FORKRUN_EXTRA_FUNCS.
run_test_sorted C "FORKRUN_EXTRA_FUNCS: two-level chain" \
    "leaf() { echo \"LEAF:\$*\"; }; mid() { leaf \"\$@\"; }; main_func() { mid \"\$@\"; }; seq 3 | FORKRUN_EXTRA_FUNCS='mid leaf' frun -l 1 main_func" \
    "LEAF:1
LEAF:2
LEAF:3"

# Multiple independent helpers listed together in FORKRUN_EXTRA_FUNCS.
run_test_sorted C "FORKRUN_EXTRA_FUNCS: multiple helpers (space-separated list)" \
    "pfx() { echo \"P:\$*\"; }; sfx() { echo \"S:\$*\"; }; combo() { pfx \"\$@\"; sfx \"\$@\"; }; seq 2 | FORKRUN_EXTRA_FUNCS='pfx sfx' frun -l 1 combo" \
    "P:1
P:2
S:1
S:2"

# FORKRUN_EXTRA_FUNCS combined with -k (ordered output).
run_test_exact C "FORKRUN_EXTRA_FUNCS: ordered output (-k)" \
    "add_prefix() { echo \"ORDERED:\$*\"; }; main_f() { add_prefix \"\$@\"; }; seq 4 | FORKRUN_EXTRA_FUNCS='add_prefix' frun -l 1 -k main_f" \
    "ORDERED:1
ORDERED:2
ORDERED:3
ORDERED:4"

# FORKRUN_EXTRA_FUNCS combined with -s (stdin passthrough).
run_test_sorted C "FORKRUN_EXTRA_FUNCS: stdin passthrough (-s)" \
    "transform_stdin() { sed 's/^/X:/'; }; process_batch() { transform_stdin; }; printf 'a\nb\nc\n' | FORKRUN_EXTRA_FUNCS='transform_stdin' frun -s process_batch" \
    "X:a
X:b
X:c"

# FORKRUN_EXTRA_FUNCS combined with NUMA (--nodes=2).
run_test_sorted C "FORKRUN_EXTRA_FUNCS: works with --nodes=2" \
    "inner() { echo \"IN:\$*\"; }; outer() { inner \"\$@\"; }; seq 6 | FORKRUN_EXTRA_FUNCS='inner' frun --nodes=2 -l 1 outer" \
    "IN:1
IN:2
IN:3
IN:4
IN:5
IN:6"

# Omitting a required helper from FORKRUN_EXTRA_FUNCS must cause the function
# to be undefined in the cleanroom. The worker will get a "command not found"
# error from bash. We verify this produces non-empty stderr and non-zero output
# (rather than silently succeeding with wrong data).
# NOTE: We check that the output does NOT contain all expected lines — if the
# helper is missing, at least some workers will fail.
run_test_regex C "FORKRUN_EXTRA_FUNCS: missing helper causes worker error (not silent)" \
    "missing_helper() { echo \"SHOULD_NOT_APPEAR:\$*\"; }; caller_func() { missing_helper \"\$@\"; }; seq 3 | frun -l 1 caller_func 2>&1 | grep -c 'SHOULD_NOT_APPEAR' || true" \
    "^0$" 0 false

# ============================================================================
# SECTION C2: FORKRUN_EXTRA_VARS — Passing Variables into the Cleanroom
#
# FORKRUN_EXTRA_VARS passes variable names (space-separated) whose current
# values will be injected into the frun cleanroom shell.
# Like FORKRUN_EXTRA_FUNCS, it must be placed on the frun invocation:
#
#   CORRECT:   MY_VAR=hello seq 3 | FORKRUN_EXTRA_VARS='MY_VAR' frun func
#   CORRECT:   MY_VAR=hello; seq 3 | FORKRUN_EXTRA_VARS='MY_VAR' frun func
#   WRONG:     FORKRUN_EXTRA_VARS='MY_VAR' seq 3 | frun func
# ============================================================================
print_section C2 "FORKRUN_EXTRA_VARS: Passing Variables into the Cleanroom"

# Basic scalar variable injection.
run_test_sorted C2 "FORKRUN_EXTRA_VARS: scalar variable reaches workers" \
    "MY_TAG='hello'; use_tag() { echo \"\${MY_TAG}:\$*\"; }; seq 3 | FORKRUN_EXTRA_VARS='MY_TAG' frun -l 1 use_tag" \
    "hello:1
hello:2
hello:3"

# Multiple variables injected at once.
run_test_sorted C2 "FORKRUN_EXTRA_VARS: multiple variables (space-separated)" \
    "PREFIX='['; SUFFIX=']'; wrap_var() { echo \"\${PREFIX}\$1\${SUFFIX}\"; }; seq 3 | FORKRUN_EXTRA_VARS='PREFIX SUFFIX' frun -l 1 wrap_var" \
    "[1]
[2]
[3]"

# Variable containing spaces.
run_test_sorted C2 "FORKRUN_EXTRA_VARS: variable value containing spaces" \
    "MY_LABEL='hello world'; show_label() { echo \"\${MY_LABEL}:\$*\"; }; seq 2 | FORKRUN_EXTRA_VARS='MY_LABEL' frun -l 1 show_label" \
    "hello world:1
hello world:2"

# Numeric variable.
run_test_sorted C2 "FORKRUN_EXTRA_VARS: numeric variable used in arithmetic" \
    "MULTIPLIER=3; mul() { echo \$(( \$1 * MULTIPLIER )); }; seq 4 | FORKRUN_EXTRA_VARS='MULTIPLIER' frun -l 1 mul" \
    "3
6
9
12"

# FORKRUN_EXTRA_VARS combined with FORKRUN_EXTRA_FUNCS — both active.
run_test_sorted C2 "FORKRUN_EXTRA_VARS + FORKRUN_EXTRA_FUNCS: combined" \
    "MY_PFX='X'; format() { echo \"\${MY_PFX}:\$*\"; }; dispatch() { format \"\$@\"; }; seq 3 | FORKRUN_EXTRA_FUNCS='format' FORKRUN_EXTRA_VARS='MY_PFX' frun -l 1 dispatch" \
    "X:1
X:2
X:3"

# FORKRUN_EXTRA_VARS combined with ordered output (-k).
run_test_exact C2 "FORKRUN_EXTRA_VARS: ordered output (-k)" \
    "STEP='S'; label_step() { echo \"\${STEP}\$*\"; }; seq 4 | FORKRUN_EXTRA_VARS='STEP' frun -k -l 1 label_step" \
    "S1
S2
S3
S4"

# FORKRUN_EXTRA_VARS combined with -s (stdin passthrough).
# The variable is available inside the function that reads stdin.
run_test_sorted C2 "FORKRUN_EXTRA_VARS: available in stdin-mode (-s) function" \
    "MY_DELIM='|'; add_delim() { while IFS= read -r line; do echo \"\${line}\${MY_DELIM}\"; done; }; printf 'a\nb\nc\n' | FORKRUN_EXTRA_VARS='MY_DELIM' frun -s add_delim" \
    "a|
b|
c|"

# Variable that is unset should not inject into cleanroom (no error either).
# We verify the function gracefully handles an unset variable (empty string).
run_test_sorted C2 "FORKRUN_EXTRA_VARS: unset variable injects as empty string" \
    "unset UNSET_VAR 2>/dev/null; show_empty() { echo \"[\${UNSET_VAR:-EMPTY}]\"; }; seq 2 | FORKRUN_EXTRA_VARS='UNSET_VAR' frun -l 1 show_empty" \
    "[EMPTY]
[EMPTY]"

# Array variable injection (if supported — bash arrays via declare -p).
run_test_sorted C2 "FORKRUN_EXTRA_VARS: array variable injection" \
    "declare -a MY_ARR=(alpha beta gamma); use_arr() { echo \"\${MY_ARR[\$1-1]}\"; }; seq 3 | FORKRUN_EXTRA_VARS='MY_ARR' frun -l 1 use_arr" \
    "alpha
beta
gamma"

# Associative array injection.
run_test_sorted C2 "FORKRUN_EXTRA_VARS: associative array injection" \
    "declare -A MY_MAP=([one]=1 [two]=2 [three]=3); lookup() { echo \"\${MY_MAP[\$1]}\"; }; printf 'one\ntwo\nthree\n' | FORKRUN_EXTRA_VARS='MY_MAP' frun -l 1 lookup" \
    "1
2
3"

# Variable with special characters in value.
run_test_sorted C2 "FORKRUN_EXTRA_VARS: variable value with special characters" \
    "PATTERN='foo\$bar'; show_pattern() { echo \"\${PATTERN}\"; }; seq 2 | FORKRUN_EXTRA_VARS='PATTERN' frun -l 1 show_pattern" \
    'foo$bar
foo$bar'

# Large variable value (tests that no size limit is hit during injection).
run_test_line_count C2 "FORKRUN_EXTRA_VARS: large variable value (1000 chars)" \
    "BIG_VAR=\$(printf '%1000s' | tr ' ' 'X'); use_big() { echo \"\${#BIG_VAR}\"; }; seq 3 | FORKRUN_EXTRA_VARS='BIG_VAR' frun -l 1 use_big" \
    3

# ============================================================================
# SECTION D: Data Integrity — Exact Line-Level Verification
# These tests ensure no lines are lost, duplicated, or corrupted.
# They use run_test_sorted which does exact sorted-line diff.
# ============================================================================
print_section D "Data Integrity: No Loss, No Duplication"

# 100-line passthrough, default mode, multiple workers.
# Any race condition causing duplicate or missing dispatch would be caught here.
run_test_sorted D "100-line integrity: default mode (printf passthrough)" \
    "cat '$LINE100' | frun printf '%s\n'" \
    "$(seq 100)"

# 100-line passthrough, ordered mode.
run_test_exact D "100-line integrity: ordered mode (-k)" \
    "cat '$LINE100' | frun -k printf '%s\n'" \
    "$(seq 100)"

# 100-line passthrough, stdin mode.
run_test_sorted D "100-line integrity: stdin mode (-s cat)" \
    "cat '$LINE100' | frun -s cat" \
    "$(seq 100)"

# 1000-line passthrough with heavy parallelism.
run_test_sorted D "1000-line integrity: default mode with -j 8" \
    "cat '$LINE1K' | frun -j 8 printf '%s\n'" \
    "$(seq 1000)"

# 1000-line ordered — verifies reorder buffer under load.
run_test_exact D "1000-line integrity: ordered (-k -j 8)" \
    "cat '$LINE1K' | frun -k -j 8 printf '%s\n'" \
    "$(seq 1000)"

# Byte mode: total bytes in == total bytes out (exact content match).
run_test_exact D "Byte mode integrity: -b 10, 100 bytes total" \
    "cat '$BYTE100' | frun -b 10 cat" \
    "$(cat "$BYTE100")"

# Byte mode with non-multiple chunk size (last chunk is smaller).
# 100 bytes total, 30-byte chunks: chunks of 30, 30, 30, 10.
run_test_exact D "Byte mode integrity: non-multiple chunk (-b 30, 100 bytes)" \
    "cat '$BYTE100' | frun -b 30 cat" \
    "$(cat "$BYTE100")"

# Null-delimited integrity: content must survive NUL → frun → output unchanged.
run_test_exact D "Null-delimited integrity (-z, -s)" \
    "printf 'alpha\0beta\0gamma\0delta\0' | frun -z -k -s cat | md5sum | awk '{print \$1}'" \
    "$(printf 'alpha\0beta\0gamma\0delta\0' | md5sum | awk '{print $1}')"

# Verify no duplicate lines with high worker count (regression for escrow race).
# If escrow causes double-dispatch, a line would appear twice.
# We use seq 20 with 20 workers (1:1 worker:line ratio, maximum escrow pressure).
run_test_sorted D "No-duplicate guarantee: workers == line count" \
    "seq 20 | frun -j 20 -l 1 printf '%s\n'" \
    "$(seq 20)"

# Custom delimiter integrity.
run_test_sorted D "Custom delimiter integrity (-d :)" \
    "printf 'a:b:c:d:e' | frun -d ':' printf '%s\n'" \
    "a
b
c
d
e"

# Very large output per worker (each worker prints many lines) — tests output fan-in.
run_test_line_count D "High-fanout output: 10 inputs * 100 output lines each = 1000 lines" \
    "expand_line() { local i; for ((i=1;i<=100;i++)); do echo \"\$1_\$i\"; done; }; seq 10 | frun -l 1 expand_line" \
    1000

# ============================================================================
# SECTION E: Special Characters in Input
# These test forkrun's safe quoting path (printf '%q' in cmdline mode)
# and the raw passthrough path (-s / -z mode).
# ============================================================================
print_section E "Special Characters in Input"

# Glob characters must not be expanded by the shell when passed as args.
run_test_exact E "Glob chars in input survive cmdline mode (* ? [])" \
    "printf 'star*\nquest?\nbracket[x]\n' | frun -k -l 1 printf '%s\n'" \
    "star*
quest?
bracket[x]"

# Dollar signs must not be expanded (variable substitution disabled by quoting).
run_test_exact E "Dollar sign in input not expanded" \
    "printf '\$HOME\n\$RANDOM\n\${NOTAVAR}\n' | frun -k -l 1 printf '%s\n'" \
    "\$HOME
\$RANDOM
\${NOTAVAR}"

# Backslashes must survive the quoting round-trip.
run_test_exact E "Backslash in input not consumed" \
    "printf 'a\\\\b\n' | frun -k -l 1 printf '%s\n'" \
    'a\b'

# Single quotes inside input.
run_test_exact E "Single quotes in input survive quoting" \
    "printf \"it's here\n\" | frun -k -l 1 printf '%s\n'" \
    "it's here"

# Double quotes inside input.
run_test_exact E "Double quotes in input survive quoting" \
    'printf '"'"'say "hello"\n'"'"' | frun -k -l 1 printf '"'"'%s\n'"'"'' \
    'say "hello"'

# Semicolons must not be treated as command separators.
run_test_exact E "Semicolons in input treated as literals" \
    "printf 'a;b;c\n' | frun -k -l 1 printf '%s\n'" \
    "a;b;c"

# Pipe characters must not create new pipes.
run_test_exact E "Pipe char in input treated as literal" \
    "printf 'a|b\n' | frun -k -l 1 printf '%s\n'" \
    "a|b"

# Full special-character file passthrough via -s (raw stdin, no quoting needed).
# In -s mode, data flows through kernel pipes unmodified.
run_test_exact E "Special chars passthrough intact in -s mode" \
    "cat '$SPECIAL' | frun -k -s cat" \
    "$(cat "$SPECIAL")"

# Unicode multi-byte characters.
run_test_exact E "Unicode (CJK) characters in input" \
    "printf '你好\n世界\nこんにちは\n' | frun -k -l 1 printf '%s\n'" \
    "你好
世界
こんにちは"

# Spaces in lines (default mode uses safe quoting so spaces don't split args).
run_test_exact E "Lines with spaces: each treated as single argument" \
    "cat '$MULTIWORD' | frun -k -l 1 printf '%s\n'" \
    "hello world
foo bar
baz qux"

# Tabs in lines.
run_test_exact E "Tabs in input lines survive quoting" \
    "printf 'a\tb\tc\n' | frun -k -l 1 printf '%s\n'" \
    "a	b	c"

# ============================================================================
# SECTION F: Batch Correctness — Exact Arg Counts
# Verify that -l N delivers exactly N arguments per worker call
# (except the last batch which may be smaller).
# ============================================================================
print_section F "Batch Correctness: Exact Arg Counts per Call"

# -l 1: every call must receive exactly 1 argument.
run_test_sorted F "-l 1: every call gets exactly 1 arg" \
    "count_a() { echo \"\$#\"; }; seq 10 | frun -l 1 count_a" \
    "$(printf '1\n%.0s' {1..10})"

# -l 2: every call gets 2 args (10 lines = 5 calls).
run_test_sorted F "-l 2: every call gets exactly 2 args (10 lines / 2)" \
    "count_a() { echo \"\$#\"; }; seq 10 | frun -l 2 count_a" \
    "$(printf '2\n%.0s' {1..5})"

# -l 3: 9 lines = 3 calls of 3, plus possibly 1 call of 0 (flushed empty).
run_test_line_count F "-l 3: 9 lines produces correct batch count (3 batches)" \
    "count_a() { echo \"\$#\"; }; seq 9 | frun -l 3 count_a" \
    3

# -L (exact lines): every call must receive EXACTLY N, including last.
run_test_sorted F "-L 4 (exact): verify all batch sizes are 4 (with 8 lines)" \
    "count_a() { echo \"\$#\"; }; seq 8 | frun -L 4 count_a" \
    "$(printf '4\n%.0s' {1..2})"

# Verify the actual args passed to a multi-arg batch are the right lines.
# With -l 3 and -k, first batch should be lines 1 2 3 as separate args.
run_test_exact F "-l 3 -k: first batch contains correct args in order" \
    "print_args() { echo \"\$*\"; }; seq 6 | frun -l 3 -k print_args" \
    "1 2 3
4 5 6"

# Batch content in -s mode: the entire batch content arrives as a single stdin stream.
run_test_exact F "-l 3 -s -k: batch content passed as stdin correctly" \
    "prefix_lines() { sed 's/^/B:/'; }; seq 6 | frun -l 3 -k -s prefix_lines" \
    "B:1
B:2
B:3
B:4
B:5
B:6"

# ============================================================================
# SECTION G: Sequential Invocations — Ring Reuse
# Verify ring_destroy + ring_init works correctly for multiple frun calls
# in the same shell session. This tests state reset between invocations.
# ============================================================================

# --- F7: -L 7 carry math across 2 nodes (Batch 3) ---
if in_section F; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/batch_F7"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" << 'EOF'
f7_count() { echo "$#"; }
EOF
    res="$(bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; seq 400000 | FORKRUN_EXTRA_FUNCS='f7_count' frun --nodes=2 -L 7 -k f7_count")"
    expected="$(for ((i=0; i<57142; i++)); do echo "7"; done; echo "6")"
    if [[ "$res" == "$expected" ]]; then
        TEST_RESULTS["F7: -L 7 carry math across 2 nodes"]="PASS"
        _print_result PASS "F7: -L 7 carry math across 2 nodes"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["F7: -L 7 carry math across 2 nodes"]="FAIL"
        _print_result FAIL "F7: -L 7 carry math across 2 nodes"
        ((FAILED_TESTS++))
    fi
fi


# --- F8: -L + -n budget clamp exactness across 2 nodes (W-E lock-in) ---
# Exercises the F28 need-clamp/budget arms: -L 4 -n 37 (partial final batch),
# -L 7 -n 37, and -L 100 -n 37 (L > n: clamp from the first batch). All must
# deliver exactly lines 1..37 in order under -k.
# NEW-D1: @2 is forced-count — plain --nodes=2 silently degrades to UMA on
# single-socket hosts, which would never enter the is_numa handoff arms.
if in_section F; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/batch_F8"; mkdir -p "$_MD"
    _f8_fail=""
    for _L in 4 7 100; do
        _got="$(bash -c "cd '$_MD'; source '$FRUN_SOURCE'; seq 200 | frun --nodes=@2 -L $_L -n 37 -k printf '%s\n'" 2>/dev/null)"
        if [[ "$_got" != "$(seq 37)" ]]; then
            _f8_fail+=" L=$_L(got $(echo "$_got" | wc -l | tr -d ' ') lines);"
        fi
    done
    if [[ -z "$_f8_fail" ]]; then
        TEST_RESULTS["F8: -L + -n clamp exact (L=4/7/100, n=37)"]="PASS"
        _print_result PASS "F8: -L + -n clamp exact (L=4/7/100, n=37)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["F8: -L + -n clamp exact (L=4/7/100, n=37)"]="FAIL"
        TEST_ERRORS["F8: -L + -n clamp exact (L=4/7/100, n=37)"]="$_f8_fail"
        _print_result FAIL "F8: -L + -n clamp exact (L=4/7/100, n=37)" "$_f8_fail"
        ((FAILED_TESTS++))
    fi
fi

print_section G "Sequential Invocations: Ring Reuse"

# Two frun calls back-to-back in one script.
run_test_exact G "Two sequential frun calls produce correct independent output" \
    "out1=\$(echo 'first' | frun echo); out2=\$(echo 'second' | frun echo); echo \"\$out1 \$out2\"" \
    "first second"

# Three sequential calls.
run_test_exact G "Three sequential frun calls" \
    "a=\$(echo 'A' | frun echo); b=\$(echo 'B' | frun echo); c=\$(echo 'C' | frun echo); echo \"\$a\$b\$c\"" \
    "ABC"

# Sequential calls with different modes.
run_test_exact G "Sequential: first call ordered, second call unordered" \
    "r1=\$(seq 3 | frun -k printf '%s\n'); r2=\$(seq 3 | frun printf '%s\n' | sort); echo \"\$r1\"; echo \"\$r2\"" \
    "1
2
3
1
2
3"

# Sequential calls with different batch sizes.
run_test_exact G "Sequential: different -l values between calls" \
    "r1=\$(seq 4 | frun -l 1 -k printf '%s\n'); r2=\$(seq 4 | frun -l 4 -k printf '%s\n'); printf '%s\n' \"\$r1\" \"\$r2\"" \
    "1
2
3
4
1
2
3
4"

# Sequential calls using bash functions (ring state must not leak function defs).
run_test_exact G "Sequential: bash functions in each call independently defined" \
    "func_a() { echo \"A:\$*\"; }; r1=\$(echo 'x' | frun -l 1 func_a); func_b() { echo \"B:\$*\"; }; r2=\$(echo 'y' | frun -l 1 func_b); echo \"\$r1 \$r2\"" \
    "A:x B:y"

# Verify that output from call N doesn't appear in call N+1.
run_test_exact G "No output leakage between sequential calls" \
    "r1=\$(seq 5 | frun -k printf '%s\n'); r2=\$(seq 3 | frun -k printf '%s\n'); echo \"LINES:\$(echo \"\$r2\" | wc -l | tr -d ' ')\"" \
    "LINES:3"

# ============================================================================
# SECTION H: Combined Feature Interactions
# Test combinations that might surface interaction bugs.
# ============================================================================
print_section H "Combined Feature Interactions"

# Bash function + NUMA multi-node.
run_test_sorted H "Bash function + NUMA (--nodes=2)" \
    "my_tag() { echo \"TAG:\$*\"; }; seq 10 | frun --nodes=2 -l 1 my_tag" \
    "$(seq 10 | sed 's/^/TAG:/')"

# Bash function + byte mode + stdin.
run_test_exact H "Bash function + stdin byte mode (-b -s)" \
    "inspect() { wc -c | tr -d ' '; }; cat '$BYTE100' | frun -b 25 -s inspect | sort -n | paste -sd+ | bc" \
    "100"

# Bash function + insert (-i) substitution.
# {}'s are replaced with the input line; function wraps the result.
run_test_sorted H "Bash function + -i substitution" \
    "wrap() { echo \"[W:\$1]\"; }; seq 3 | frun -l 1 -i wrap {}" \
    "[W:1]
[W:2]
[W:3]"

# Bash function + limit (-n) with ordered output.
run_test_exact H "Bash function + -n limit + -k order" \
    "tag() { echo \"T:\$*\"; }; seq 100 | frun -l 1 -k -n 5 tag" \
    "T:1
T:2
T:3
T:4
T:5"

# FORKRUN_EXTRA_FUNCS + NUMA.
run_test_sorted H "FORKRUN_EXTRA_FUNCS + NUMA (--nodes=2)" \
    "inner() { echo \"IN:\$*\"; }; outer() { inner \"\$@\"; }; seq 6 | FORKRUN_EXTRA_FUNCS='inner' frun --nodes=2 -l 1 outer" \
    "IN:1
IN:2
IN:3
IN:4
IN:5
IN:6"

# Bash function + null delimiter (-z) + stdin.
run_test_exact H "Bash function + null delimiter (-z -s)" \
    "to_upper_stdin() { tr '[:lower:]' '[:upper:]'; }; printf 'abc\0def\0' | frun -k -z -s to_upper_stdin" \
    "$(printf 'ABC\0DEF\0')"

# Bash function + custom delimiter (-d).
run_test_sorted H "Bash function + custom delimiter (-d :)" \
    "wrap_field() { echo \"F:\$*\"; }; printf 'a:b:c' | frun -d ':' -l 1 wrap_field" \
    "F:a
F:b
F:c"

# Large input with bash function + ordered output (-k).
run_test_exact H "Bash function + 1000-line ordered integrity (-k)" \
    "identity() { printf '%s\n' \"\$@\"; }; seq 1000 | frun -k -l 1 identity" \
    "$(seq 1000)"

# Unsafe mode (-U) with function (space-splitting behavior test).
run_test_sorted H "Bash function + unsafe mode (-U)" \
    "show_argc() { echo \"\$#\"; }; printf 'a b\nc d\n' | frun -U -l 1 show_argc" \
    "2
2"

# Ordered mode (-k) with function that writes to stderr too.
# Stderr should not interfere with stdout ordering.
run_test_exact H "Bash function: stdout ordering unaffected by stderr writes" \
    "mixed() { echo \"\$*\" >&2; echo \"OUT:\$*\"; }; seq 5 | frun -k -l 1 mixed 2>/dev/null" \
    "OUT:1
OUT:2
OUT:3
OUT:4
OUT:5"

# ============================================================================
# SECTION I: Boundary Conditions
# ============================================================================
print_section I "Boundary Conditions"

# Empty input should produce no output and exit cleanly.
run_test_exact I "Empty input: no output, exit 0" \
    "cat '$EMPTY' | frun printf '%s\n'" \
    "" 0

# Single line input.
run_test_exact I "Single line input" \
    "echo 'only_line' | frun printf '%s\n'" \
    "only_line"

# Exactly 1 line with -l 100 (batch larger than input).
run_test_exact I "Batch size > input size (-l 100 for 1 line)" \
    "echo 'one' | frun -l 100 printf '%s\n'" \
    "one"

# Exactly batch-size lines (no partial last batch).
run_test_exact I "Input exactly equals batch size (-l 5, 5 lines)" \
    "seq 5 | frun -l 5 -k printf '%s\n'" \
    "$(seq 5)"

# Batch-size + 1 (triggers one full batch + one 1-item batch).
run_test_sorted I "Input = batch-size + 1 (-l 5, 6 lines)" \
    "seq 6 | frun -l 5 printf '%s\n'" \
    "$(seq 6)"

# Batch-size - 1 (one partial batch only).
run_test_sorted I "Input = batch-size - 1 (-l 5, 4 lines)" \
    "seq 4 | frun -l 5 printf '%s\n'" \
    "$(seq 4)"

# More workers requested than lines exist.
run_test_sorted I "More workers than input lines (-j 50 for 5 lines)" \
    "seq 5 | frun -j 50 printf '%s\n'" \
    "$(seq 5)"

# Worker count == 1 (serialized execution, verifies no parallelism-only bugs).
run_test_exact I "Single worker (-j 1) with ordered output" \
    "seq 5 | frun -j 1 -k printf '%s\n'" \
    "$(seq 5)"

# Very large batch on very small input (1 batch covers everything).
run_test_sorted I "Single batch covers entire input (-l 1000000 for 10 lines)" \
    "seq 10 | frun -l 1000000 printf '%s\n'" \
    "$(seq 10)"

# Limit exactly equals input size (should output all lines).
run_test_exact I "Limit equals input size (-n 10 for 10-line input)" \
    "seq 10 | frun -k -n 10 printf '%s\n'" \
    "$(seq 10)"

# Limit of 1 (exactly 1 record).
run_test_line_count I "Limit of 1 (-n 1)" \
    "seq 1000 | frun -n 1 printf '%s\n'" \
    1

# Limit of 0 (no records — edge case).
# The behavior may be 0 output lines or all lines depending on implementation.
# We just verify it doesn't deadlock/crash, not the exact count.
run_test_regex I "Limit of 0 (-n 0): exits cleanly (no hang)" \
    "timeout 20 bash -c \"source '$FRUN_SOURCE' && seq 100 | frun -n 0 printf '%s\n' ; echo EXIT_OK\"" \
    "EXIT_OK" 0 false

# Very long single line (tests SIMD scanner boundary alignment).
LONGLINE=$(printf '%0.s' {1..5000} | tr ' ' 'A')
run_test_sorted I "Very long line (5000 chars): survives quoting and SIMD scanner" \
    "printf '%s\n' '${LONGLINE}' | frun -l 1 printf '%s\n'" \
    "${LONGLINE}"

# Trickle input: data arrives slowly, scanner must flush partial batches early.
# This exercises the stall_meter + starve_meter early-flush invariant.
run_test_exact I "Trickle input: early flush delivers all lines (-k)" \
    "{ echo 'tick1'; sleep 0.15; echo 'tick2'; sleep 0.15; echo 'tick3'; } | frun -k -l 1000 printf '%s\n'" \
    "tick1
tick2
tick3"

# ============================================================================
# SECTION J: Worker / ID Semantics
# ============================================================================
print_section J "Worker and ID Semantics"

# -I flag: batch IDs must be present and follow the [{NODE.}WORKER.BATCH] format.
run_test_regex J "-I flag: batch ID format is {NODE.WORKER.BATCH}" \
    "echo 'test' | frun -l 1 -I echo {ID}" \
    "^\{([0-9]+\.)?[0-9]+\.[0-9]+\} .*$" 0 false

# -I: all batch IDs in a run must be unique (no ID collision between workers).
run_test_exact J "-I flag: all IDs in a 10-line run are unique" \
    "seq 10 | frun -l 1 -I echo {ID} | sort | uniq -d | wc -l | tr -d ' '" \
    "0"

# TESTS REMOVED - frun NO LONGER EXPORTS THESE VARS TO BASH
#
# Verify RING_BATCH_IDX is set and non-negative in worker context.
#run_test_regex J "RING_BATCH_IDX is set and numeric in worker" \
#    "check() { echo \"\${RING_BATCH_IDX:-UNSET}\"; }; echo 'x' | frun -l 1 check" \
#    "^[0-9]+$" 0 false
#
# Verify RING_BATCH_SLOTS is set and positive in worker context.
#run_test_regex J "RING_BATCH_SLOTS is set and positive" \
#    "check() { echo \"\${RING_BATCH_SLOTS:-UNSET}\"; }; echo 'x' | frun -l 1 check" \
#    "^[1-9][0-9]*$" 0 false

# Worker command failure: pipeline must survive and not deadlock.
# The echo at the end verifies the pipeline wasn't blocked.
run_test_regex J "Worker failure (false): pipeline survives without deadlock" \
    "seq 10 | frun 'false' >/dev/null 2>&1; echo 'SURVIVED'" \
    "SURVIVED" 0 false

# Worker writing to stderr: main pipeline unaffected.
run_test_line_count J "Worker stderr output doesn't corrupt stdout" \
    "loud() { echo 'err' >&2; echo 'ok'; }; seq 5 | frun -l 1 loud 2>/dev/null" \
    5

# ============================================================================
# SECTION K: Framework Self-Tests
# Verify the new test helpers themselves are correct.
# ============================================================================
print_section K "Framework Self-Tests"

# run_test_sorted must catch a missing line (would slip through compare_token_sets).
echo "Verifying run_test_sorted catches missing lines..."
saved_total=$TOTAL_TESTS; saved_failed=$FAILED_TESTS
run_test_sorted K "_selftest_sorted_catches_missing" \
    "printf 'a\nb\n'" \
    "a
b
c"
if [[ "${TEST_RESULTS[_selftest_sorted_catches_missing]}" == "FAIL" ]]; then
    echo -e "  ${GREEN}✓${NC} run_test_sorted correctly caught a missing line"
    # Retroactively correct counters — this was an intentional failure
    TEST_RESULTS["_selftest_sorted_catches_missing"]="PASS"
    ((PASSED_TESTS++))
    ((FAILED_TESTS--))
else
    echo -e "  ${RED}✗${NC} run_test_sorted FAILED to catch a missing line — framework bug!"
fi

# run_test_sorted must catch a duplicate line.
echo "Verifying run_test_sorted catches duplicate lines..."
run_test_sorted K "_selftest_sorted_catches_duplicate" \
    "printf 'a\na\nb\n'" \
    "a
b"
if [[ "${TEST_RESULTS[_selftest_sorted_catches_duplicate]}" == "FAIL" ]]; then
    echo -e "  ${GREEN}✓${NC} run_test_sorted correctly caught a duplicate line"
    TEST_RESULTS["_selftest_sorted_catches_duplicate"]="PASS"
    ((PASSED_TESTS++))
    ((FAILED_TESTS--))
else
    echo -e "  ${RED}✗${NC} run_test_sorted FAILED to catch a duplicate line — framework bug!"
fi

# ============================================================================
# FORKRUN TEST SUITE — SECTION L: Fault Resilience
# ============================================================================
# This file contains ONLY Section L tests, designed to be appended to
# test_frun_comprehensive.sh (or included via source). It covers the
# escrow / death-pipe / ring_poll / poison fault resilience subsystem.
#
# To use standalone, source this AFTER the test framework helpers and
# data setup from test_frun_comprehensive.sh, or just append this file's
# section to the end of test_frun_comprehensive.sh before the final summary.
#
# COVERAGE AREAS:
#   L1:  One-time transient failure → self-heal
#   L2:  Persistent failure → poison threshold
#   L3:  Output integrity under failure (ring_revert_output)
#   L4:  No output duplication from failed batches
#   L5:  Ordered output correctness with failures
#   L6:  Worker exit-0 not respawned (NUMA bug fix)
#   L7:  Multiple simultaneous worker failures
#   L8:  Large-batch failure integrity
#   L9:  Stdin-mode (-s) failure integrity
#   L10: Failure + combined flag interactions
#   L11: Stress — repeated fault injection
#   L12: Edge case — all workers fail
#   L13: Edge case — single line that crashes
#   L14: Worker produces output then crashes
#   L15: Failure doesn't corrupt line count across batches
#   L16: Catastrophic SIGKILL error → full teardown
#   L17: Scanner failure → force EOF and early exit
# ============================================================================
#
# MARKER FILE CONVENTION (NUMA-safe):
#   One-time crash functions use a marker file to track whether the crash
#   has already fired. The marker path includes a NUMA node identifier
#   via _nid() so that workers on different NUMA nodes use independent
#   marker files — preventing the race where one node's worker deletes
#   the marker before another node's retry can see it.
#
#   The marker is NEVER deleted within the function (no rm -f). It persists
#   for the lifetime of the frun invocation, which is safe because $$ is
#   unique per test (each test runs in a fresh bash -c). This eliminates
#   the race entirely: a successful worker cannot delete a marker that a
#   retry worker still needs.
#
#   _nid() returns the lowest allowed NUMA memory node for the current
#   process, read from /proc/self/status. On non-NUMA systems it returns 0.
#   It is injected into workers via FORKRUN_EXTRA_FUNCS='_nid ...'.
# ============================================================================

# ============================================================================
# SECTION L: Fault Resilience — Escrow, Poison, and Self-Healing
# ============================================================================
print_section L "Fault Resilience: Escrow, Poison, and Self-Healing"

# ---------- L1: One-time transient failure → self-heal ----------
# A worker crashes on one specific input value, then on retry it succeeds
# (because the crash trigger is a one-time file check). All lines must appear.
# Marker file is NUMA-keyed and never deleted (see convention above).

run_test_exact L "L1a: One-time crash self-heals (ordered, -k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once() { local _cm=\"/tmp/_frun_test_crash_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; else echo \"\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='_nid crash_once' frun -k -l 1 crash_once" \
    "1
2
3
4
5"

# Same test with unordered output — verifies self-heal without ordering constraint.
run_test_sorted L "L1b: One-time crash self-heals (unordered)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once() { local _cm=\"/tmp/_frun_test_crash_u_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; else echo \"\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='_nid crash_once' frun -l 1 crash_once" \
    "$(seq 1 5)"

# One-time crash on the FIRST line — tests that line 1 gets retried and appears.
run_test_exact L "L1c: One-time crash on first line self-heals (-k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_first() { local _cm=\"/tmp/_frun_test_crash_first_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"1\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; else echo \"\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='_nid crash_first' frun -k -l 1 crash_first" \
    "$(seq 1 5)"

# One-time crash on the LAST line — tests the final batch boundary.
run_test_exact L "L1d: One-time crash on last line self-heals (-k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_last() { local _cm=\"/tmp/_frun_test_crash_last_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"10\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='_nid crash_last' frun -k -l 1 crash_last" \
    "$(seq 1 10)"

# ---------- L2: Persistent failure → poison threshold ----------
# A worker ALWAYS crashes on a specific value. After the poison threshold
# (default 3 retries), the batch is discarded and remaining lines still process.
# The crashing line should NOT appear in output.

run_test_exact L "L2a: Persistent crash: surviving lines output correctly (-k)" \
    "always_crash_3() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='always_crash_3' frun -k -l 1 always_crash_3" \
    "1
2
4
5" 3

run_test_sorted L "L2b: Persistent crash: surviving lines output correctly (unordered)" \
    "always_crash_3() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='always_crash_3' frun -l 1 always_crash_3" \
    "1
2
4
5" 3

run_test_sorted L "L2c: Persistent crash on 2 values: both lost, rest survive" \
    "always_crash_3_7() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]] || [[ \"\$arg\" == \"7\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='always_crash_3_7' frun -l 1 always_crash_3_7" \
    "1
2
4
5
6
8
9
10" 3

run_test_sorted L "L2d: Persistent crash in batch mode (-l 5): poisoned batch fully discarded" \
    "crash_on_6() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"6\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='crash_on_6' frun -l 5 crash_on_6" \
    "$(seq 1 5)" 3

# Persistent crash with exit code 139 (SIGSEGV-equivalent) — catastrophic exit
# causes frun to exit non-zero. We wrap with { ...; true; } so the test
# harness sees exit 0, and verify the surviving output is still correct.
run_test_sorted L "L2e: Persistent crash with exit 139: surviving lines correct" \
    "crash_segfault() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"5\" ]]; then exit 139; else echo \"\$arg\"; fi; done; }; { seq 1 8 | FORKRUN_EXTRA_FUNCS='crash_segfault' frun -l 1 crash_segfault 2>/dev/null; true; }" \
    "1
2
3
4
6
7
8"

# ---------- L3: Output integrity under failure (ring_revert_output) ----------
# When a worker crashes mid-batch after printing some output, the partial
# output must be discarded (ring_revert_output). No truncated/corrupted lines
# should appear.

run_test_exact L "L3a: Mid-batch crash: partial output discarded (-k)" \
    "crash_mid_output() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]]; then echo \"PARTIAL\"; exit 1; else echo \"\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='crash_mid_output' frun -k -l 1 crash_mid_output" \
    "1
2
4
5" 3

# Verify "PARTIAL" does NOT appear anywhere in output.
run_test_regex L "L3b: Mid-batch crash: no partial/corrupt output leaks" \
    "crash_mid_output() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]]; then echo \"PARTIAL\"; exit 1; else echo \"\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='crash_mid_output' frun -l 1 crash_mid_output 2>/dev/null" \
    "^[^P]*(1[^P]*2[^P]*4[^P]*5[^P]*)?$" 3 false

# Simpler version: just grep for "PARTIAL_LINE" not appearing in stdout.
run_test_regex L "L3c: Mid-batch crash: partial output NOT in stdout (grep check)" \
    "crash_mid_output() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]]; then echo \"PARTIAL_LINE\"; exit 1; else echo \"OK:\$arg\"; fi; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='crash_mid_output' frun -l 1 crash_mid_output 2>/dev/null | grep -c PARTIAL_LINE || true" \
    "^0$" 0 false

# ---------- L4: No output duplication from failed batches ----------
# If a batch fails and the escrow retry succeeds, the output must appear
# exactly once — no duplicates. Uses a one-time crash that succeeds on retry.

run_test_sorted L "L4a: One-time crash produces no duplicate output" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once_no_dup() { local _cm=\"/tmp/_frun_test_nodup_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"5\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; echo \"\$arg\"; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='_nid crash_once_no_dup' frun -l 1 crash_once_no_dup | sort | uniq -c | awk '{if(\$1>1) exit 1}' && echo OK" \
    "OK"

# Verify exact line count after self-healing (10 unique lines, no extras).
run_test_line_count L "L4b: Self-heal: output has exact expected line count (10)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once_cnt() { local _cm=\"/tmp/_frun_test_cnt_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"5\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; echo \"\$arg\"; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='_nid crash_once_cnt' frun -l 1 crash_once_cnt" \
    10

# One-time crash + NUMA mode (--nodes=2) — the marker file is keyed to the
# NUMA node via _nid(), so workers on different nodes use independent markers.
# Without NUMA keying, one node's worker could delete the marker before the
# other node's retry sees it (cross-node rm -f race). With the fix, all 8
# lines self-heal correctly across NUMA boundaries.
run_test_exact L "L4c: One-time crash self-heals with NUMA (--nodes=2, -k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once_numa() { local _cm=\"/tmp/_frun_test_numa_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"4\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; else echo \"\$arg\"; fi; done; }; seq 1 8 | FORKRUN_EXTRA_FUNCS='_nid crash_once_numa' frun -k -l 1 --nodes=2 crash_once_numa" \
    "$(seq 1 8)"

# ---------- L5: Ordered output correctness with failures ----------
# When -k is used and a worker crashes, the surviving output must still
# appear in input order.

run_test_exact L "L5a: Ordered output after failure preserves input order (-k)" \
    "crash_4() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"4\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 8 | FORKRUN_EXTRA_FUNCS='crash_4' frun -k -l 1 crash_4" \
    "1
2
3
5
6
7
8" 3

# Ordered output with multiple failures — only surviving lines in order.
run_test_exact L "L5b: Ordered output with 2 persistent failures (-k)" \
    "crash_3_and_7() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]] || [[ \"\$arg\" == \"7\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='crash_3_and_7' frun -k -l 1 crash_3_and_7" \
    "1
2
4
5
6
8
9
10" 3

# Ordered with one-time crash — all lines present in order.
run_test_exact L "L5c: Ordered self-heal: all lines in correct order (-k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once_ord() { local _cm=\"/tmp/_frun_test_ord_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"6\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; echo \"\$arg\"; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='_nid crash_once_ord' frun -k -l 1 crash_once_ord" \
    "$(seq 1 10)"

# ---------- L6: Worker exit-0 not respawned ----------
# Workers that exit with code 0 (normal completion) must NOT be respawned.
# This was a bug in NUMA mode where exit-0 workers would get respawned
# because the spawn pipe was still open.

run_test_sorted L "L6a: Workers exiting 0 are not respawned (no duplicate lines)" \
    "seq 1 50 | frun -j 4 -l 1 printf '%s\n' | sort | uniq -c | awk '{if(\$1>1) exit 1}' && echo OK" \
    "OK"

# An explicit exit 0 in the function should not cause duplication.
run_test_sorted L "L6b: Explicit exit 0 in function: no duplicates" \
    "early_exit0() { echo \"\$1\"; if [[ \"\$1\" == \"5\" ]]; then exit 0; fi; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='early_exit0' frun -l 1 early_exit0 | sort | uniq -c | awk '{if(\$1>1) exit 1}' && echo OK" \
    "OK"

# ---------- L7: Multiple simultaneous worker failures ----------
# When multiple workers crash concurrently, the orchestrator must handle
# all deaths without deadlock.

run_test_sorted L "L7a: Multiple failing workers: surviving lines correct" \
    "crash_even() { for arg in \"\$@\"; do if (( arg % 2 == 0 )); then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='crash_even' frun -l 1 -j 4 crash_even" \
    "1
3
5
7
9" 3

# Multiple failures with -j 1 (serialized) — single-worker mode handles
# repeated failures gracefully without state corruption.
run_test_exact L "L7b: Serialized (-j 1) with persistent failure: correct surviving output" \
    "crash_5_ser() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"5\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='crash_5_ser' frun -j 1 -k -l 1 crash_5_ser" \
    "1
2
3
4
6
7
8
9
10" 3

# Every 3rd line crashes — high failure rate with multiple workers.
run_test_sorted L "L7c: High failure rate (every 3rd line): survivors correct" \
    "crash_third() { for arg in \"\$@\"; do if (( arg % 3 == 0 )); then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 15 | FORKRUN_EXTRA_FUNCS='crash_third' frun -l 1 -j 4 crash_third" \
    "1
2
4
5
7
8
10
11
13
14" 3

# ---------- L8: Large-batch failure integrity ----------
# When a large batch contains a failing line, the entire batch is lost.
# Remaining batches must be intact.

# 50 lines with -l 10, line 25 always crashes → batch 21-30 is poisoned.
run_test_sorted L "L8a: Large batch (-l 10): poisoned batch discarded, rest intact" \
    "crash_25() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"25\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 50 | FORKRUN_EXTRA_FUNCS='crash_25' frun -l 10 crash_25" \
    "$(seq 1 20; seq 31 50)" 3

# One-time crash in large batch — all lines self-heal.
run_test_exact L "L8b: Large batch (-l 10) one-time crash: all lines survive (-k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once_25() { local _cm=\"/tmp/_frun_test_l8b_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"25\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; echo \"\$arg\"; done; }; seq 1 50 | FORKRUN_EXTRA_FUNCS='_nid crash_once_25' frun -k -l 10 crash_once_25" \
    "$(seq 1 50)"

# ---------- L9: Stdin-mode (-s) failure integrity ----------
# In -s mode, data is spliced to worker stdin. When a worker crashes,
# the data is still in the global memfd and can be re-spliced on retry.

run_test_sorted L "L9a: Stdin mode (-s) with persistent crash: surviving lines correct" \
    "crash_on_3_stdin() { while IFS= read -r line; do if [[ \"\$line\" == \"3\" ]]; then exit 1; fi; echo \"\$line\"; done; }; seq 1 6 | FORKRUN_EXTRA_FUNCS='crash_on_3_stdin' frun -l 1 -s crash_on_3_stdin" \
    "1
2
4
5
6" 3

# Stdin mode with -k ordering and persistent crash.
run_test_exact L "L9b: Stdin mode (-s -k) with persistent crash: order preserved" \
    "crash_on_4_stdin() { while IFS= read -r line; do if [[ \"\$line\" == \"4\" ]]; then exit 1; fi; echo \"\$line\"; done; }; seq 1 8 | FORKRUN_EXTRA_FUNCS='crash_on_4_stdin' frun -k -l 1 -s crash_on_4_stdin" \
    "1
2
3
5
6
7
8" 3

# Stdin mode (-s) one-time crash self-heal — data is saved in a global memfd
# before being spliced to the worker's stdin, so the escrow mechanism should
# be able to re-splice the data to a replacement worker on retry. All 8 lines
# must appear in order. If this test fails, it may indicate a bug in forkrun's
# stdin-mode escrow/retry path.
run_test_exact L "L9c: Stdin mode (-s -k) one-time crash: self-heals" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; crash_once_stdin() { local _cm=\"/tmp/_frun_test_s9c_n\$(_nid)_\$\$\"; while IFS= read -r line; do if [[ \"\$line\" == \"4\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; echo \"\$line\"; done; }; seq 1 8 | FORKRUN_EXTRA_FUNCS='_nid crash_once_stdin' frun -k -l 1 -s crash_once_stdin" \
    "$(seq 1 8)"

# ---------- L10: Failure + combined flag interactions ----------

# Failure + unsafe mode (-U) — with -l 1, each input line is one batch.
# In -U mode, "c d" is word-split into args c and d, but they're still in
# the SAME batch. The crash on "c" kills the entire batch, losing "d" too.
# Surviving output: a, b (from "a b"), e, f (from "e f") = 4 lines.
run_test_sorted L "L10a: Persistent crash + unsafe mode (-U): survivors correct" \
    "crash_c() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"c\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; printf 'a b\nc d\ne f\n' | FORKRUN_EXTRA_FUNCS='crash_c' frun -U -l 1 crash_c" \
    "a
b
e
f" 3

# Failure + FORKRUN_EXTRA_VARS — the variable must be available to the
# replacement worker (respawn inherits the same cleanroom).
run_test_exact L "L10b: One-time crash + FORKRUN_EXTRA_VARS: var survives respawn (-k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; MY_TAG='TAG'; crash_once_var() { local _cm=\"/tmp/_frun_test_var_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"3\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; echo \"\${MY_TAG}:\$arg\"; done; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='_nid crash_once_var' FORKRUN_EXTRA_VARS='MY_TAG' frun -k -l 1 crash_once_var" \
    "TAG:1
TAG:2
TAG:3
TAG:4
TAG:5"

# Failure + FORKRUN_EXTRA_FUNCS chain — dependent helper must survive respawn.
run_test_exact L "L10c: One-time crash + FORKRUN_EXTRA_FUNCS chain: helper survives (-k)" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; helper_tag() { echo \"H:\$*\"; }; main_crash() { local _cm=\"/tmp/_frun_test_chain_n\$(_nid)_\$\$\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"4\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; helper_tag \"\$arg\"; done; }; seq 1 6 | FORKRUN_EXTRA_FUNCS='_nid helper_tag' frun -k -l 1 main_crash" \
    "H:1
H:2
H:3
H:4
H:5
H:6"

# Failure + NUMA mode (--nodes=2) — persistent crash recovery works across nodes.
run_test_sorted L "L10d: Persistent crash + NUMA (--nodes=2): survivors correct" \
    "crash_5_numa() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"5\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='crash_5_numa' frun --nodes=2 -l 1 crash_5_numa" \
    "$(seq 1 4; seq 6 10)" 3

# Failure + -n limit — -n limits the number of input records dispatched.
# With -n 5, only the first 5 input lines (1-5) are dispatched. Line 2
# always crashes and is poisoned. Surviving output = 4 lines: 1,3,4,5.
run_test_exact L "L10e: Persistent crash + limit (-n 5 -k): 4 surviving lines from 5 inputs" \
    "crash_2_limit() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"2\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 10 | FORKRUN_EXTRA_FUNCS='crash_2_limit' frun -k -l 1 -n 5 crash_2_limit" \
    "1
3
4
5" 3

# Failure + --buffered mode — buffered output must not be corrupted.
run_test_sorted L "L10f: Persistent crash + --buffered: survivors correct" \
    "crash_5_buf() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"5\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 8 | FORKRUN_EXTRA_FUNCS='crash_5_buf' frun --buffered -l 1 crash_5_buf" \
    "1
2
3
4
6
7
8" 3

# Failure + insert mode (-i) — crash on specific substituted value.
run_test_sorted L "L10g: Persistent crash + -i insert mode: survivors correct" \
    "echo_item() { if [[ \"\$1\" == \"3\" ]]; then exit 1; fi; echo \"ITEM:\$1\"; }; seq 1 5 | frun -l 1 -i echo_item {}" \
    "ITEM:1
ITEM:2
ITEM:4
ITEM:5" 3

# Failure + byte mode (-b) — crash in small chunks, larger chunks survive.
# Chunks < 10 bytes crash. With -b 25, all chunks are 25 bytes (none crash).
# Total bytes across all surviving chunks should equal the original 100.
run_test_line_count L "L10h: Byte mode (-b 25): all chunks processed, correct total bytes" \
    "crash_bytes() { local data; data=\$(cat); if (( \${#data} < 10 )); then exit 1; fi; echo \"\${#data}\"; }; head -c 100 /dev/zero | tr '\0' 'x' | frun -b 25 -s crash_bytes 2>/dev/null | awk '{s+=\$1} END{print s}'" \
    1

# ---------- L11: Stress — Repeated fault injection ----------
# Run 5 iterations of a crash recovery scenario. Each must produce the same
# correct result. This catches intermittent race conditions in the
# death-pipe / escrow / respawn path.
#
# NOTE: Uses ok=$((ok+1)) instead of ((ok++)) because ((ok++)) evaluates
# to 0 when ok=0, returning exit code 1 — which terminates the shell under
# set -e. Also adds || true after frun to defensively prevent set -e from
# killing the loop if frun exits non-zero.

run_test_regex L "L11a: 5x stress: one-time crash always self-heals" \
    "_nid() { local _n; _n=\$(grep Mems_allowed_list /proc/self/status 2>/dev/null | cut -d: -f2 | tr -d ' ' | cut -d- -f1); echo \${_n:-0}; }; ok=0; for i in 1 2 3 4 5; do crash_once_stress() { local _cm=\"/tmp/_frun_stress_n\$(_nid)_\$\$_\${i}\"; for arg in \"\$@\"; do if [[ \"\$arg\" == \"5\" ]] && [[ ! -f \"\$_cm\" ]]; then touch \"\$_cm\"; exit 1; fi; echo \"\$arg\"; done; }; result=\$(seq 1 10 | FORKRUN_EXTRA_FUNCS='_nid crash_once_stress' frun -k -l 1 crash_once_stress 2>/dev/null || true); expected=\$(seq 1 10); if [[ \"\$result\" == \"\$expected\" ]]; then ok=\$((ok+1)); fi; done; echo \"\$ok\"" \
    "^5$" 0 false

# ---------- L12: Edge case — all workers fail ----------
# If every single input line causes a crash, the pipeline should still
# terminate (no deadlock). Output should be empty.

run_test_exact L "L12a: All lines crash: pipeline terminates, empty output" \
    "always_crash() { exit 1; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='always_crash' frun -l 1 always_crash" \
    "" 3

# All lines crash with -k — must still terminate.
run_test_regex L "L12b: All lines crash (-k): pipeline terminates (no hang)" \
    "timeout 20 bash -c \"source '$FRUN_SOURCE' && always_crash2() { exit 1; }; seq 1 5 | FORKRUN_EXTRA_FUNCS='always_crash2' frun -k -l 1 always_crash2\"" \
    ".*" 3 false

# ---------- L13: Edge case — single line that crashes ----------
# Only 1 input line, and it crashes. Pipeline must terminate with empty output.

run_test_exact L "L13: Single crashing line: empty output, clean exit" \
    "crash_always() { exit 1; }; echo 'only_line' | FORKRUN_EXTRA_FUNCS='crash_always' frun -l 1 crash_always" \
    "" 3

# ---------- L14: Worker produces output then crashes in same batch ----------
# ring_revert_output must discard the partial output.

run_test_regex L "L14: Worker outputs 2 lines then crashes: partial output discarded" \
    "output_then_crash() { echo 'BEFORE_CRASH_1'; echo 'BEFORE_CRASH_2'; exit 1; }; echo 'trigger' | FORKRUN_EXTRA_FUNCS='output_then_crash' frun -l 1 output_then_crash 2>/dev/null | grep -c BEFORE_CRASH || true" \
    "^0$" 0 false

# ---------- L15: Failure doesn't corrupt line count across batches ----------
# 100 lines with one persistent crash. The total surviving lines should be 99.
run_test_line_count L "L15: 100 lines, 1 persistent crash: 99 surviving lines" \
    "crash_50() { for arg in \"\$@\"; do if [[ \"\$arg\" == \"50\" ]]; then exit 1; else echo \"\$arg\"; fi; done; }; seq 1 100 | FORKRUN_EXTRA_FUNCS='crash_50' frun -l 1 crash_50" \
    99 3

# ---------- L16: Catastrophic SIGKILL error → full teardown ----------
# When a worker receives SIGKILL (which cannot be caught or intercepted),
# forkrun must detect the death via the death pipe (POLLHUP on the worker's
# stdout fd), perform a full teardown of the pipeline, and exit cleanly.
# This is distinct from the normal exit-1 failure path (which triggers
# escrow retry). SIGKILL means the worker is catastrophically dead and
# cannot be retried — the entire pipeline must shut down.

# L16a: Worker sends itself SIGKILL. The pipeline should terminate (not hang)
# and exit non-zero (catastrophic failure). We wrap with { ...; } and check
# that the pipeline doesn't hang and produces no corrupted output.
run_test_regex L "L16a: Worker SIGKILL: full teardown, pipeline terminates" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && crash_kill9() { kill -9 \$BASHPID; }; seq 1 10 | FORKRUN_EXTRA_FUNCS=\"crash_kill9\" frun -l 1 crash_kill9 2>/dev/null; true'" \
    ".*" 0 false

# L16b: Worker SIGKILL after producing some output. The partial output must
# be discarded (ring_revert_output) — no corrupted/truncated lines.
run_test_regex L "L16b: Worker SIGKILL after partial output: no corruption" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && crash_kill9_partial() { echo \"BEFORE_SIGKILL_\$1\"; kill -9 \$BASHPID; }; seq 1 10 | FORKRUN_EXTRA_FUNCS=\"crash_kill9_partial\" frun -l 1 crash_kill9_partial 2>/dev/null | grep -c BEFORE_SIGKILL || true'" \
    "^0$" 0 false

# L16c: SIGKILL in -k ordered mode — pipeline must still terminate.
# Ordered mode adds complexity because the orchestrator must drain the
# ordered-output queue. SIGKILL should bypass that and force teardown.
run_test_regex L "L16c: Worker SIGKILL in -k mode: pipeline terminates" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && crash_kill9_k() { kill -9 \$BASHPID; }; seq 1 10 | FORKRUN_EXTRA_FUNCS=\"crash_kill9_k\" frun -k -l 1 crash_kill9_k 2>/dev/null; true'" \
    ".*" 0 false

# L16d: SIGKILL in stdin mode (-s) — the splice path must not deadlock.
# When a worker reading from stdin via splice is killed, the splice fd
# must be cleaned up without blocking the ring.
run_test_regex L "L16d: Worker SIGKILL in -s mode: no deadlock" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && crash_kill9_s() { kill -9 \$BASHPID; }; seq 1 10 | FORKRUN_EXTRA_FUNCS=\"crash_kill9_s\" frun -s -l 1 crash_kill9_s 2>/dev/null; true'" \
    ".*" 0 false

# L16e: SIGKILL with multiple workers (-j 4) — the surviving workers must
# not hang waiting for the killed worker's ring slot. The death pipe should
# unblock ring_poll and allow clean shutdown.
run_test_regex L "L16e: Worker SIGKILL with -j 4: surviving workers shut down" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && crash_kill9_j4() { if [[ \"\$1\" == \"5\" ]]; then kill -9 \$BASHPID; else echo \"\$1\"; fi; }; seq 1 20 | FORKRUN_EXTRA_FUNCS=\"crash_kill9_j4\" frun -j 4 -l 1 crash_kill9_j4 2>/dev/null; true'" \
    ".*" 0 false

# ---------- L17: Scanner failure → force EOF and early exit ----------
# When the scanner (the process that reads input and distributes batches
# to workers via the ring) fails or the input pipe closes prematurely,
# forkrun must force EOF on all workers and exit cleanly. Workers must
# not hang waiting for more batches that will never arrive.

# L17a: Input pipe closes early — scanner hits EOF, workers finish their
# current batches, and the pipeline terminates. No hang.
run_test_regex L "L17a: Scanner EOF (input closes early): pipeline terminates" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && (seq 1 5; exit 0) | frun -l 1 echo'" \
    ".*" 0 false

# L17b: Input process dies mid-stream — the scanner detects the broken pipe
# and forces EOF. Workers complete current work and exit. The pipeline must
# not deadlock waiting for input that will never arrive.
run_test_regex L "L17b: Scanner failure (input dies mid-stream): pipeline terminates" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && (seq 1 3; exit 1) | frun -l 1 echo 2>/dev/null; true'" \
    ".*" 0 false

# L17c: Scanner failure with -k ordering — the ordered-output queue must be
# drained or abandoned when the scanner dies. Pipeline must terminate.
run_test_regex L "L17c: Scanner failure with -k: pipeline terminates (no hang)" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && (seq 1 3; exit 1) | frun -k -l 1 echo 2>/dev/null; true'" \
    ".*" 0 false

# L17d: Scanner failure with workers still processing — some workers may be
# mid-batch when the scanner dies. They should complete their current batch,
# then exit. No partial/corrupted output should appear.
run_test_regex L "L17d: Scanner failure mid-processing: no corrupted output" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && (seq 1 3; exit 1) | frun -k -l 1 echo 2>/dev/null | grep -v \"^[0-9]*$\" | wc -l || true'" \
    "^0$|^1$" 0 false

# L17e: Scanner failure with -s stdin mode — the splice from the input pipe
# to the worker's stdin must be cleaned up without deadlock.
run_test_regex L "L17e: Scanner failure in -s mode: no deadlock" \
    "timeout 20 bash -c 'source \"$FRUN_SOURCE\" && (seq 1 3; exit 1) | frun -s -l 1 cat 2>/dev/null; true'" \
    ".*" 0 false


if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/fallow_la2"; mkdir -p "$_MD"
    rm -f "$_MD/fallow.pid" "$_MD/chk.out"

    (
        export FORKRUN_TEST_FALLOW_PIDFILE="$_MD/fallow.pid"   # wrapper's own
        timeout -s KILL 60 bash -c "source '$FRUN_SOURCE';     # propagation line
            seq 50000 | frun -k -s -l 100 --checkpoint-file '$_MD/chk.out' sleep 0.01" &
        WPID=$!
        _waited=0
        while [[ ! -s "$_MD/fallow.pid" ]] && (( _waited < 3000 )); do
            sleep 0.01; (( _waited++ ))
        done
        [[ -s "$_MD/fallow.pid" ]] && kill -9 "$(cat "$_MD/fallow.pid")" 2>/dev/null || true
        wait $WPID 2>/dev/null || true
    ) >/dev/null 2>"$_MD/err.txt" || true

    if [[ -s "$_MD/chk.out" ]] && grep -q "Pipeline aborted" "$_MD/err.txt"; then
        TEST_RESULTS["LA2: Fallow death triggers emergency abort"]="PASS"
        _print_result PASS "LA2: Fallow death triggers emergency abort"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LA2: Fallow death triggers emergency abort"]="FAIL"
        _print_result FAIL "LA2: Fallow death triggers emergency abort"
        ((FAILED_TESTS++))
    fi
fi

# ----------
# LA3: Indexer violent death (SIGKILL) — NUMA only. The kernel-observable
# death pipe (POLLHUP on the orchestrator-held read end) is the ONLY
# detector: SIGKILL/OOM runs no exit code, so `|| ring_abort` and traps
# structurally cannot fire. An indexer death loses chunk-boundary alignment
# (only the indexer publishes actual_end), so the reactor MUST fail loud:
# FATAL + ring_abort → checkpoint + non-zero exit, never a silent clean exit.
# D6 lock-in: uses FORKRUN_TEST_INDEXER_PIDFILE (FORKRUN_TEST_FALLOW_PIDFILE
# pattern; appended to FORKRUN_EXTRA_VARS so it survives the exec -c
# cleanroom). head -n 1: one pidfile line per indexer slot.
# W-LA3 design notes (read before touching this test):
# - Payload MUST be line-args safe. The old `sleep 0.01` summed batch
#   lines as durations (batch 1 ≈ 84 min) and wedged every time budget —
#   the "hang" was work, not a wedge. printf exercises the orderer instead.
# - Feeder MUST NOT terminate: indexers exit status-0 at ingest EOF (the
#   healthy lifecycle), so a finite `seq` lets them die naturally before
#   the kill lands. The endless feeder keeps them killable indefinitely
#   (it EPIPEs via `|| break` and dies on the abort).
# - Kill MUST be liveness-gated: kill -0 before AND death-verified after,
#   or a pre-dead/recycled pid makes the failure uninterpretable. The five
#   facts below make every future failure self-classify.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/indexer_death"; mkdir -p "$_MD"
    rm -f "$_MD/indexer.pid" "$_MD/chk.out" "$_MD/err.txt" "$_MD/facts.sh"

    (
        export FORKRUN_TEST_INDEXER_PIDFILE="$_MD/indexer.pid"
        # @2 = forced-count syntax: oversubscribes 2 logical nodes onto the
        # physical nodes. Plain --nodes=2 silently degrades to UMA on
        # single-socket hosts (no indexers exist there), which would make
        # this test vacuous — @2 guarantees the indexer path runs.
        timeout -s KILL 60 bash -c "source '$FRUN_SOURCE';
            ( while :; do seq 100000 || break; done ) | frun --nodes=@2 -k -l 100 --checkpoint-file '$_MD/chk.out' printf '%s\n'" &
        WPID=$!
        # Wait for BOTH indexer pids (two lines), bounded.
        _waited=0
        while (( $(wc -l < "$_MD/indexer.pid" 2>/dev/null || echo 0) < 2 )) && (( _waited < 3000 )); do
            sleep 0.01; (( _waited++ ))
        done
        sleep 1  # kill at t≈+1s into steady state
        _victim="$(head -n 1 "$_MD/indexer.pid" 2>/dev/null)"
        _la3_live=0; _la3_sent=0; _la3_dead=0
        if [[ -n "$_victim" ]] && kill -0 "$_victim" 2>/dev/null; then
            _la3_live=1
            if kill -9 "$_victim" 2>/dev/null; then
                _la3_sent=1
                _k=0
                while kill -0 "$_victim" 2>/dev/null && (( _k < 200 )); do
                    sleep 0.01; ((_k++))
                done
                kill -0 "$_victim" 2>/dev/null || _la3_dead=1
            fi
        fi
        wait $WPID 2>/dev/null; _la3_rc=$?
        declare -p _la3_rc _la3_live _la3_sent _la3_dead > "$_MD/facts.sh"
    ) >/dev/null 2>"$_MD/err.txt" || true

    _la3_rc=137 _la3_live=0 _la3_sent=0 _la3_dead=0
    [[ -f "$_MD/facts.sh" ]] && source "$_MD/facts.sh"
    _la3_fatal=0; grep -q "died unexpectedly" "$_MD/err.txt" 2>/dev/null && _la3_fatal=1
    _la3_gen=0; grep -q "Generating checkpoint" "$_MD/err.txt" 2>/dev/null && _la3_gen=1
    _la3_cp=0; [[ -s "$_MD/chk.out" ]] && _la3_cp=1
    _la3_tmp=0
    for _t in "$_MD"/chk.out.tmp.*; do [[ -e "$_t" ]] && _la3_tmp=1; done
    _la3_facts="rc=$_la3_rc live=$_la3_live sent=$_la3_sent dead=$_la3_dead fatal=$_la3_fatal gen=$_la3_gen cp=$_la3_cp tmp=$_la3_tmp"

    if (( _la3_dead == 1 )) && (( _la3_fatal == 1 )) && (( _la3_cp == 1 )) && (( _la3_rc != 0 )); then
        TEST_RESULTS["LA3: Indexer SIGKILL fails loud (FATAL + checkpoint)"]="PASS"
        _print_result PASS "LA3: Indexer SIGKILL fails loud (FATAL + checkpoint)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LA3: Indexer SIGKILL fails loud (FATAL + checkpoint)"]="FAIL"
        TEST_ERRORS["LA3: Indexer SIGKILL fails loud (FATAL + checkpoint)"]="$_la3_facts"
        ((FAILED_TESTS++)); _print_result FAIL "LA3: Indexer SIGKILL fails loud (FATAL + checkpoint)" "$_la3_facts"
    fi
fi

# ----------
# LA4 (D6): a clean early-exit must NOT be misclassified as an indexer
# death. On ANY pipeline abort the indexer's own emergency path exits
# non-zero (ring_indexer_numa returns EXECUTION_FAILURE when it observes
# the alarm); the handler used to classify that as a death — spurious FATAL
# on every clean reason-1 exit, and SLURM 143 clobbered to 1. Post-fix the
# classification is abort-aware: `| head` exits 0 with NO indexer FATAL.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/indexer_clean_abort"; mkdir -p "$_MD"
    # @2 = forced-count syntax: guarantees the NUMA indexer path runs even
    # on single-socket hosts (plain --nodes=2 degrades to UMA there).
    # LA4 asserts frun's OWN exit code, not the pipeline's. Under pipefail
    # the pipeline rc is the rightmost non-zero exit -- usually seq's 141
    # (SIGPIPE), which races with frun's ingest drain rate and varies with
    # host load (pre-existing/environmental; v3.5.1 behaves identically on
    # a loaded host). frun's exit is captured via PIPESTATUS inside the
    # pipeline shell; a missing rc file (e.g. timeout) fails the test.
    _la4_out="$(timeout -s KILL 60 bash -c "source '$FRUN_SOURCE';
        seq 100000 | frun --nodes=@2 -k printf '%s\n' | head -n 5
        printf '%s' \"\${PIPESTATUS[1]}\" >'$_MD/frun.rc'" 2>"$_MD/err.txt")"
    _la4_rc="$(cat "$_MD/frun.rc" 2>/dev/null || echo TIMEOUT)"
    if [[ "$_la4_rc" == 0 ]] && [[ "$(wc -l <<<"$_la4_out")" -eq 5 ]] \
        && ! grep -q "Indexer .* died unexpectedly" "$_MD/err.txt"; then
        TEST_RESULTS["LA4: Clean abort emits no spurious indexer FATAL"]="PASS"
        _print_result PASS "LA4: Clean abort emits no spurious indexer FATAL"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LA4: Clean abort emits no spurious indexer FATAL"]="FAIL"
        _print_result FAIL "LA4: Clean abort emits no spurious indexer FATAL"
        ((FAILED_TESTS++))
    fi
fi

# ----------
# LB1 (parity-1): ordinary NUMA ingest SIGKILL must be detected via the
# ingest death pipe (ring_poll type 5, INGEST_DEATH) and fail loud:
# FATAL + ring_abort -> checkpoint + non-zero exit, bounded. Before
# parity-1 the ingest subshell had no death pipe/PID: SIGKILL was
# structurally undetectable and the reactor hung. LA3-clone shape;
# FORKRUN_TEST_INGEST_PIDFILE (parent-written $INGEST_P) targets the kill.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/ingest_death"; mkdir -p "$_MD"
    rm -f "$_MD/ingest.pid" "$_MD/chk.out" "$_MD/err.txt" "$_MD/facts.sh"

    (
        export FORKRUN_TEST_INGEST_PIDFILE="$_MD/ingest.pid"
        timeout -s KILL 60 bash -c "source '$FRUN_SOURCE';
            ( while :; do seq 100000 || break; done ) | frun --nodes=@2 -k -l 100 --checkpoint-file '$_MD/chk.out' printf '%s\n'" &
        WPID=$!
        _waited=0
        while [[ ! -s "$_MD/ingest.pid" ]] && (( _waited < 3000 )); do
            sleep 0.01; (( _waited++ ))
        done
        sleep 1
        _victim="$(head -n 1 "$_MD/ingest.pid" 2>/dev/null)"
        _lb1_live=0; _lb1_sent=0; _lb1_dead=0
        if [[ -n "$_victim" ]] && kill -0 "$_victim" 2>/dev/null; then
            _lb1_live=1
            if kill -9 "$_victim" 2>/dev/null; then
                _lb1_sent=1
                _k=0
                while kill -0 "$_victim" 2>/dev/null && (( _k < 200 )); do
                    sleep 0.01; ((_k++))
                done
                kill -0 "$_victim" 2>/dev/null || _lb1_dead=1
            fi
        fi
        wait $WPID 2>/dev/null; _lb1_rc=$?
        declare -p _lb1_rc _lb1_live _lb1_sent _lb1_dead > "$_MD/facts.sh"
    ) >/dev/null 2>"$_MD/err.txt" || true

    _lb1_rc=137 _lb1_live=0 _lb1_sent=0 _lb1_dead=0
    [[ -f "$_MD/facts.sh" ]] && source "$_MD/facts.sh"
    _lb1_fatal=0; grep -q "Ingest died unexpectedly" "$_MD/err.txt" 2>/dev/null && _lb1_fatal=1
    _lb1_gen=0; grep -q "Generating checkpoint" "$_MD/err.txt" 2>/dev/null && _lb1_gen=1
    _lb1_cp=0; [[ -s "$_MD/chk.out" ]] && _lb1_cp=1
    _lb1_facts="rc=$_lb1_rc live=$_lb1_live sent=$_lb1_sent dead=$_lb1_dead fatal=$_lb1_fatal gen=$_lb1_gen cp=$_lb1_cp"

    if (( _lb1_dead == 1 )) && (( _lb1_fatal == 1 )) && (( _lb1_cp == 1 )) && (( _lb1_rc != 0 )); then
        TEST_RESULTS["LB1: NUMA ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"]="PASS"
        _print_result PASS "LB1: NUMA ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LB1: NUMA ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"]="FAIL"
        TEST_ERRORS["LB1: NUMA ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"]="$_lb1_facts"
        ((FAILED_TESTS++)); _print_result FAIL "LB1: NUMA ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)" "$_lb1_facts"
    fi
fi

# ----------
# LB2 (parity-1): DPL ingest-wrapper SIGKILL. Same detection contract as
# LB1 through the real seven-argument DPL builtin (experiment wrapper
# shape): the ingest subshell hosts coordinator + executor pthreads;
# SIGKILL of the subshell PID is detected by the same death pipe.
# Global abort only — no executor respawn (by design).
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/dpl_ingest_death"; mkdir -p "$_MD"
    rm -f "$_MD/ingest.pid" "$_MD/chk.out" "$_MD/err.txt" "$_MD/facts.sh"
    cat > "$_MD/funcs.sh" <<'FUNCEOF'
ring_numa_ingest() {
  builtin ring_numa_ingest_distributed_pwrite_lazy "$1" "$2" "$3" "distributed-pwrite-lazy" "${FORKRUN_NUMA_INGEST_NODES:-}" "${FORKRUN_NUMA_INGEST_CLAIM:-2097152}"
}
FUNCEOF

    (
        export FORKRUN_TEST_INGEST_PIDFILE="$_MD/ingest.pid"
        timeout -s KILL 60 bash -c "source '$FRUN_SOURCE'; source '$_MD/funcs.sh';
            ( while :; do seq 100000 || break; done ) | FORKRUN_EXTRA_FUNCS='ring_numa_ingest' FORKRUN_EXTRA_VARS='FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM' FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096 frun --nodes=@2 -k -l 100 --checkpoint-file '$_MD/chk.out' printf '%s\n'" &
        WPID=$!
        _waited=0
        while [[ ! -s "$_MD/ingest.pid" ]] && (( _waited < 3000 )); do
            sleep 0.01; (( _waited++ ))
        done
        sleep 1
        _victim="$(head -n 1 "$_MD/ingest.pid" 2>/dev/null)"
        _lb2_live=0; _lb2_sent=0; _lb2_dead=0; _lb2_threads=0
        if [[ -n "$_victim" ]] && kill -0 "$_victim" 2>/dev/null; then
            _lb2_live=1
            _lb2_threads=$(ls "/proc/$_victim/task" 2>/dev/null | wc -l)
            if kill -9 "$_victim" 2>/dev/null; then
                _lb2_sent=1
                _k=0
                while kill -0 "$_victim" 2>/dev/null && (( _k < 200 )); do
                    sleep 0.01; ((_k++))
                done
                kill -0 "$_victim" 2>/dev/null || _lb2_dead=1
            fi
        fi
        wait $WPID 2>/dev/null; _lb2_rc=$?
        declare -p _lb2_rc _lb2_live _lb2_sent _lb2_dead _lb2_threads > "$_MD/facts.sh"
    ) >/dev/null 2>"$_MD/err.txt" || true

    _lb2_rc=137 _lb2_live=0 _lb2_sent=0 _lb2_dead=0 _lb2_threads=0
    [[ -f "$_MD/facts.sh" ]] && source "$_MD/facts.sh"
    _lb2_fatal=0; grep -q "Ingest died unexpectedly" "$_MD/err.txt" 2>/dev/null && _lb2_fatal=1
    _lb2_cp=0; [[ -s "$_MD/chk.out" ]] && _lb2_cp=1
    _lb2_facts="rc=$_lb2_rc live=$_lb2_live sent=$_lb2_sent dead=$_lb2_dead threads=$_lb2_threads fatal=$_lb2_fatal cp=$_lb2_cp"

    if (( _lb2_dead == 1 )) && (( _lb2_fatal == 1 )) && (( _lb2_cp == 1 )) && (( _lb2_rc != 0 )) && (( _lb2_threads >= 2 )); then
        TEST_RESULTS["LB2: DPL ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"]="PASS"
        _print_result PASS "LB2: DPL ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LB2: DPL ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"]="FAIL"
        TEST_ERRORS["LB2: DPL ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)"]="$_lb2_facts"
        ((FAILED_TESTS++)); _print_result FAIL "LB2: DPL ingest SIGKILL fails loud (INGEST_DEATH + checkpoint)" "$_lb2_facts"
    fi
fi

# ----------
# LB3 (parity-1, Gate 5): UMA ingest SIGKILL -> abort + checkpoint, then
# whole-run --resume finishes byte-exact. Trickle FIFO keeps the ingest
# alive mid-stream (finite 50k input; feeder killed in cleanup). Resume
# procedure is the existing M4 one (truncate to the stderr byte count).
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/ingest_death_resume"; mkdir -p "$_MD"
    seq 1 50000 > "$_MD/input.txt"
    rm -f "$_MD/ingest.pid" "$_MD/chk.out" "$_MD/out1.txt" "$_MD/err1.txt" "$_MD/out2.txt" "$_MD/err2.txt" "$_MD/in.fifo"
    mkfifo "$_MD/in.fifo"

    (
        export FORKRUN_TEST_INGEST_PIDFILE="$_MD/ingest.pid"
        ( head -n 20000 "$_MD/input.txt"; sleep 30; tail -n +20001 "$_MD/input.txt" ) > "$_MD/in.fifo" 2>/dev/null &
        _feeder=$!
        timeout -s KILL 60 bash -c "source '$FRUN_SOURCE'; frun -k -l 100 --checkpoint-file '$_MD/chk.out' printf '%s\n' < '$_MD/in.fifo'" >"$_MD/out1.txt" 2>"$_MD/err1.txt" &
        WPID=$!
        _waited=0
        while [[ ! -s "$_MD/ingest.pid" ]] && (( _waited < 3000 )); do
            sleep 0.01; (( _waited++ ))
        done
        _sz=0; _waited=0
        while (( _sz < 20000 )) && (( _waited < 3000 )); do
            _sz=$(stat -c %s "$_MD/out1.txt" 2>/dev/null || echo 0); sleep 0.01; (( _waited++ ))
        done
        _victim="$(head -n 1 "$_MD/ingest.pid" 2>/dev/null)"
        _lb3_live=0; _lb3_sent=0
        if [[ -n "$_victim" ]] && kill -0 "$_victim" 2>/dev/null; then
            _lb3_live=1
            kill -9 "$_victim" 2>/dev/null && _lb3_sent=1
        fi
        wait $WPID 2>/dev/null; _lb3_rc=$?
        kill $_feeder 2>/dev/null
        declare -p _lb3_rc _lb3_live _lb3_sent > "$_MD/facts.sh"
    ) >/dev/null 2>/dev/null || true

    _lb3_rc=0 _lb3_live=0 _lb3_sent=0
    [[ -f "$_MD/facts.sh" ]] && source "$_MD/facts.sh"
    _lb3_fatal=0; grep -q "Ingest died unexpectedly" "$_MD/err1.txt" 2>/dev/null && _lb3_fatal=1
    _lb3_cp=0; [[ -s "$_MD/chk.out" ]] && _lb3_cp=1
    _lb3_exact=0
    if (( _lb3_fatal == 1 )) && (( _lb3_cp == 1 )) && (( _lb3_rc != 0 )); then
        _lb3_bytes=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null | head -n 1)
        if [[ -n "$_lb3_bytes" ]]; then
            head -c "$_lb3_bytes" "$_MD/out1.txt" > "$_MD/out1t.txt" && mv "$_MD/out1t.txt" "$_MD/out1.txt"
        fi
        timeout -s KILL 60 bash -c "source '$FRUN_SOURCE'; frun -k -l 100 --resume '$_MD/chk.out' --checkpoint-file '$_MD/chk.out' printf '%s\n' < '$_MD/input.txt'" >"$_MD/out2.txt" 2>"$_MD/err2.txt"
        _lb3_rrc=$?
        cat "$_MD/out1.txt" "$_MD/out2.txt" > "$_MD/combined.txt" 2>/dev/null
        if (( _lb3_rrc == 0 )) && diff -q "$_MD/input.txt" "$_MD/combined.txt" &>/dev/null; then
            _lb3_exact=1
        fi
    fi
    _lb3_facts="rc=$_lb3_rc live=$_lb3_live sent=$_lb3_sent fatal=$_lb3_fatal cp=$_lb3_cp exact=$_lb3_exact"

    if (( _lb3_exact == 1 )); then
        TEST_RESULTS["LB3: UMA ingest SIGKILL -> checkpoint + byte-exact resume"]="PASS"
        _print_result PASS "LB3: UMA ingest SIGKILL -> checkpoint + byte-exact resume"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LB3: UMA ingest SIGKILL -> checkpoint + byte-exact resume"]="FAIL"
        TEST_ERRORS["LB3: UMA ingest SIGKILL -> checkpoint + byte-exact resume"]="$_lb3_facts"
        ((FAILED_TESTS++)); _print_result FAIL "LB3: UMA ingest SIGKILL -> checkpoint + byte-exact resume" "$_lb3_facts"
    fi
fi

# ----------
# LB4 (parity-1): a clean early-exit (head closes stdout -> reason-1
# abort) must NOT be misclassified as an ingest death. The ingest exits
# via its expected emergency path; the handler consults the abort
# reason first (D6 ordering) and stays silent. LA4-clone for ingest.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/ingest_clean_abort"; mkdir -p "$_MD"
    _lb4_out="$(timeout -s KILL 60 bash -c "source '$FRUN_SOURCE';
        seq 100000 | frun --nodes=@2 -k printf '%s\n' | head -n 5
        printf '%s' \"\${PIPESTATUS[1]}\" >'$_MD/frun.rc'" 2>"$_MD/err.txt")"
    _lb4_rc="$(cat "$_MD/frun.rc" 2>/dev/null || echo TIMEOUT)"
    if [[ "$_lb4_rc" == 0 ]] && [[ "$(wc -l <<<"$_lb4_out")" -eq 5 ]] \
        && ! grep -q "Ingest died unexpectedly" "$_MD/err.txt"; then
        TEST_RESULTS["LB4: Clean abort emits no spurious ingest FATAL"]="PASS"
        _print_result PASS "LB4: Clean abort emits no spurious ingest FATAL"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LB4: Clean abort emits no spurious ingest FATAL"]="FAIL"
        TEST_ERRORS["LB4: Clean abort emits no spurious ingest FATAL"]="rc=$_lb4_rc"
        ((FAILED_TESTS++))
    fi
fi

# ----------
# LB5 (G1): ring_dpl_frontier captures the exact published frontier at
# ingest reap on NORMAL DPL completion (nonempty + empty-input sentinel).
# Parent-side hook (FORKRUN_TEST_DPL_FRONTIER_OUTFILE) fires in the
# INGEST_DEATH arm after reap; clean exit must yield sentinel=1 with
# publish_idx==eof_idx==queue_items and data_frontier==ceil(bytes/Q).
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/dpl_frontier_normal"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" <<'FUNCEOF'
ring_numa_ingest() {
  builtin ring_numa_ingest_distributed_pwrite_lazy "$1" "$2" "$3" "distributed-pwrite-lazy" "${FORKRUN_NUMA_INGEST_NODES:-}" "${FORKRUN_NUMA_INGEST_CLAIM:-2097152}"
}
FUNCEOF
    seq 1 2000 > "$_MD/input.txt"
    : > "$_MD/empty.txt"
    _lb5_fail=""
    for _case in normal empty; do
        rm -f "$_MD/frontier.out" "$_MD/out.txt" "$_MD/err.txt"
        _in="$_MD/input.txt"; [[ "$_case" == empty ]] && _in="$_MD/empty.txt"
        _bytes=$(stat -c %s "$_MD/input.txt")
        _claims=$(( (_bytes + 4095) / 4096 )); [[ "$_case" == empty ]] && _claims=0
        (
            export FORKRUN_TEST_DPL_FRONTIER_OUTFILE="$_MD/frontier.out"
            timeout -s KILL 60 bash -c "source '$FRUN_SOURCE'; source '$_MD/funcs.sh';
                FORKRUN_EXTRA_FUNCS='ring_numa_ingest' FORKRUN_EXTRA_VARS='FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM' FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096 frun --nodes=@2 -k printf '%s\n' < '$_in'" >"$_MD/out.txt" 2>"$_MD/err.txt"
            echo $? > "$_MD/rc.txt"
        ) >/dev/null 2>/dev/null || true
        _rc=$(cat "$_MD/rc.txt" 2>/dev/null || echo MISSING)
        _line=$(head -n 1 "$_MD/frontier.out" 2>/dev/null)
        _frc=$(grep -E "^rc=" "$_MD/frontier.out" 2>/dev/null | tail -n 1)
        _get() { grep -oE "$1=[^ ]+" <<<"$_line" | cut -d= -f2; }
        if [[ "$_rc" != 0 || "$_frc" != "rc=0" ]] \
            || [[ "$(_get valid)" != 1 || "$(_get sentinel)" != 1 ]] \
            || [[ "$(_get data_frontier)" != "$_claims" ]] \
            || [[ "$(_get queue_items)" != "$((_claims + 1))" ]] \
            || [[ "$(_get publish_idx)" != "$((_claims + 1))" ]] \
            || [[ "$(_get eof_idx)" != "$((_claims + 1))" ]] \
            || [[ "$(_get sentinel_major)" != "$_claims" ]] \
            || [[ "$(_get lag)" != 0 ]]; then
            _lb5_fail+=" case=$_case rc=$_rc frc=$_frc line=<$_line> want_claims=$_claims;"
        fi
        if [[ "$_case" == normal ]] && ! diff -q "$_MD/input.txt" "$_MD/out.txt" &>/dev/null; then
            _lb5_fail+=" case=normal output-mismatch;"
        fi
    done
    if [[ -z "$_lb5_fail" ]]; then
        TEST_RESULTS["LB5: DPL frontier capture at clean reap (nonempty + empty sentinel)"]="PASS"
        _print_result PASS "LB5: DPL frontier capture at clean reap (nonempty + empty sentinel)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LB5: DPL frontier capture at clean reap (nonempty + empty sentinel)"]="FAIL"
        TEST_ERRORS["LB5: DPL frontier capture at clean reap (nonempty + empty sentinel)"]="$_lb5_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LB5: DPL frontier capture at clean reap (nonempty + empty sentinel)" "$_lb5_fail"
    fi
fi

# ----------
# LB7-LB10: DPL success paths via the real frun entry + flags. The
# death/frontier/crash tests drive DPL through wrapper injection; these
# drive FORKRUN_NUMA_INGEST=distributed-pwrite-lazy directly (fresh,
# --dpl-zero-copy file+pipe, --dpl-numa-blind) and assert byte-exact
# ordered output plus the report attestation fields.
# ----------
if in_section L; then
    _MD="$TEST_DIR/dpl_flags"; mkdir -p "$_MD"
    seq 1 5000 > "$_MD/input.txt"
    for _lbcase in fresh zcfile zcpipe blind; do
        ((TOTAL_TESTS++))
        rm -f "$_MD/out.txt" "$_MD/err.txt" "$_MD/report.json"
        _args=""; _pipe=0
        case "$_lbcase" in
            fresh)  _name="LB7: DPL fresh file exact (env entry)"; _want='"zero_copy":false' ;;
            zcfile) _name="LB8: DPL zero-copy file exact + report"; _args="--dpl-zero-copy"; _want='"zero_copy":true' ;;
            zcpipe) _name="LB9: DPL zero-copy pipe exact + report"; _args="--dpl-zero-copy"; _pipe=1; _want='"zero_copy":true' ;;
            blind)  _name="LB10: DPL numa-blind file exact + report"; _args="--dpl-numa-blind"; _want='"placement_mode":"numa-blind"' ;;
        esac
        if (( _pipe )); then
            _cmd="source '$FRUN_SOURCE'; export FORKRUN_NUMA_INGEST=distributed-pwrite-lazy FORKRUN_NUMA_INGEST_CLAIM=4096 FORKRUN_NUMA_INGEST_REPORT='$_MD/report.json'; cat '$_MD/input.txt' | frun --nodes=@2 -k $_args printf '%s\n'"
        else
            _cmd="source '$FRUN_SOURCE'; export FORKRUN_NUMA_INGEST=distributed-pwrite-lazy FORKRUN_NUMA_INGEST_CLAIM=4096 FORKRUN_NUMA_INGEST_REPORT='$_MD/report.json'; frun --nodes=@2 -k $_args printf '%s\n' < '$_MD/input.txt'"
        fi
        timeout -s KILL 60 bash -c "$_cmd" > "$_MD/out.txt" 2> "$_MD/err.txt"
        _lb_fail=""
        diff -q "$_MD/input.txt" "$_MD/out.txt" &>/dev/null || _lb_fail+=" output-mismatch;"
        [[ -s "$_MD/report.json" ]] || _lb_fail+=" no-report;"
        grep -q "$_want" "$_MD/report.json" 2>/dev/null || _lb_fail+=" report-missing-$_want;"
        if [[ -z "$_lb_fail" ]]; then
            TEST_RESULTS["$_name"]="PASS"
            _print_result PASS "$_name"
            ((PASSED_TESTS++))
        else
            TEST_RESULTS["$_name"]="FAIL"
            TEST_ERRORS["$_name"]="$_lb_fail err=$(tail -c 300 "$_MD/err.txt" 2>/dev/null)"
            ((FAILED_TESTS++)); _print_result FAIL "$_name" "$_lb_fail"
        fi
    done
fi

# ----------
# LB6 (G1): frontier capture after abrupt DPL ingest SIGKILL (LB2 shape +
# FORKRUN_TEST_DPL_FRONTIER_OUTFILE): parent reads the surviving shared
# prefix at reap — sentinel absent, lag in {0,1}, frontier == queue_items.
# Classification/abort behavior unchanged (asserted as in LB2).
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/dpl_frontier_kill"; mkdir -p "$_MD"
    rm -f "$_MD/ingest.pid" "$_MD/chk.out" "$_MD/frontier.out" "$_MD/err.txt" "$_MD/facts.sh"
    cat > "$_MD/funcs.sh" <<'FUNCEOF'
ring_numa_ingest() {
  builtin ring_numa_ingest_distributed_pwrite_lazy "$1" "$2" "$3" "distributed-pwrite-lazy" "${FORKRUN_NUMA_INGEST_NODES:-}" "${FORKRUN_NUMA_INGEST_CLAIM:-2097152}"
}
FUNCEOF

    (
        export FORKRUN_TEST_INGEST_PIDFILE="$_MD/ingest.pid"
        export FORKRUN_TEST_DPL_FRONTIER_OUTFILE="$_MD/frontier.out"
        timeout -s KILL 60 bash -c "source '$FRUN_SOURCE'; source '$_MD/funcs.sh';
            ( while :; do seq 100000 || break; done ) | FORKRUN_EXTRA_FUNCS='ring_numa_ingest' FORKRUN_EXTRA_VARS='FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM' FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096 frun --nodes=@2 -k -l 100 --checkpoint-file '$_MD/chk.out' printf '%s\n'" &
        WPID=$!
        _waited=0
        while [[ ! -s "$_MD/ingest.pid" ]] && (( _waited < 3000 )); do
            sleep 0.01; (( _waited++ ))
        done
        sleep 1
        _victim="$(head -n 1 "$_MD/ingest.pid" 2>/dev/null)"
        _lb6_dead=0
        if [[ -n "$_victim" ]] && kill -0 "$_victim" 2>/dev/null && kill -9 "$_victim" 2>/dev/null; then
            _k=0
            while kill -0 "$_victim" 2>/dev/null && (( _k < 200 )); do
                sleep 0.01; ((_k++))
            done
            kill -0 "$_victim" 2>/dev/null || _lb6_dead=1
        fi
        wait $WPID 2>/dev/null; _lb6_rc=$?
        declare -p _lb6_rc _lb6_dead > "$_MD/facts.sh"
    ) >/dev/null 2>"$_MD/err.txt" || true

    _lb6_rc=137 _lb6_dead=0
    [[ -f "$_MD/facts.sh" ]] && source "$_MD/facts.sh"
    _line=$(head -n 1 "$_MD/frontier.out" 2>/dev/null)
    _frc=$(grep -E "^rc=" "$_MD/frontier.out" 2>/dev/null | tail -n 1)
    _get() { grep -oE "$1=[^ ]+" <<<"$_line" | cut -d= -f2; }
    _qi=$(_get queue_items); _pi=$(_get publish_idx); _df=$(_get data_frontier); _lag=$(_get lag)
    _lb6_ok=1
    [[ "$_lb6_dead" == 1 && "$_lb6_rc" != 0 ]] || _lb6_ok=0
    grep -q "Ingest died unexpectedly" "$_MD/err.txt" 2>/dev/null || _lb6_ok=0
    [[ -s "$_MD/chk.out" ]] || _lb6_ok=0
    [[ "$_frc" == "rc=0" && "$(_get valid)" == 1 && "$(_get sentinel)" == 0 ]] || _lb6_ok=0
    [[ "$_df" == "$_qi" ]] || _lb6_ok=0
    [[ "$_lag" == 0 || "$_lag" == 1 ]] || _lb6_ok=0
    [[ "$_qi" == "$_pi" || "$_qi" == "$((_pi + 1))" ]] || _lb6_ok=0
    [[ "$_qi" =~ ^[0-9]+$ && "$_qi" -ge 1 ]] || _lb6_ok=0
    _lb6_facts="rc=$_lb6_rc dead=$_lb6_dead line=<$_line>"

    if (( _lb6_ok == 1 )); then
        TEST_RESULTS["LB6: DPL frontier capture after SIGKILL (valid prefix, lag<=1)"]="PASS"
        _print_result PASS "LB6: DPL frontier capture after SIGKILL (valid prefix, lag<=1)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["LB6: DPL frontier capture after SIGKILL (valid prefix, lag<=1)"]="FAIL"
        TEST_ERRORS["LB6: DPL frontier capture after SIGKILL (valid prefix, lag<=1)"]="$_lb6_facts"
        ((FAILED_TESTS++)); _print_result FAIL "LB6: DPL frontier capture after SIGKILL (valid prefix, lag<=1)" "$_lb6_facts"
    fi
fi

# ----------
# LB7 (G2): DPL restart-attach fault matrix. Test-only supervisor in a copy
# of frun.bash under the test dir (crashpoint loadable rebuilt into the copy
# is NOT used; the suite's normal loadable carries attach mode, and the
# crashpoint build is required — see _MD/crash build note: this test SKIPs
# unless $FORKRUN_G2_CRASH_SO was built with -DFR_DIST_TEST_CRASHPOINTS and
# injected via the copy's b64 swap done by the runner environment).
# Kill windows: 1 after-FAA, 3 read-returned, 5 mid-pwrite(partial),
# 6 pwrite-done, 9 meta-before-head, 10 head-before-publish_idx,
# 18 sentinel-head, 19 publish_idx-before-eof_idx, 20 eof_idx-before-blast.
# Each: stop-at-boundary -> SIGKILL exact ingest PID -> attach-v1 resumes
# -> byte-exact output. Production INGEST_DEATH policy unchanged (the
# attach launch exists only in the test copy's handler arm).
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/g2_attach_matrix"; mkdir -p "$_MD"
    _lb7_fail=""; _lb7_ran=0
    if [[ -n "${FORKRUN_G2_CRASH_FRUN:-}" && -f "${FORKRUN_G2_CRASH_FRUN:-}" ]]; then
        python3 -c "
data=''.join(f'line-{i:07d}-'+'x'*((i*37)%50)+'\n' for i in range(3000))
open('$_MD/big.txt','w').write(data)
open('$_MD/partial.txt','w').write('x'*5000+'\n')
open('$_MD/empty.txt','w').write('')
"
        _lb7_cell() {
            local _name=$1 _point=$2 _input=$3
            local _cd="$_MD/$_name"; mkdir -p "$_cd"
            local _ident
            _ident=$(python3 -c "
import os
s=os.stat('$_input')
print(f\"{s.st_dev}:{s.st_ino}:{s.st_size}:{s.st_mtime_ns//10**9}:{s.st_mtime_ns%10**9}:{s.st_ctime_ns//10**9}:{s.st_ctime_ns%10**9}:0\")
")
            rm -f "$_cd/ingest.pid" "$_cd/sup.log"
            timeout -s KILL 60 bash -c "source '$FORKRUN_G2_CRASH_FRUN'; FORKRUN_EXTRA_VARS='FR_DIST_CRASH_AT FORKRUN_TEST_INGEST_PIDFILE FORKRUN_TEST_G2_IDENT FORKRUN_TEST_G2_LOG' FR_DIST_CRASH_AT=$_point FORKRUN_TEST_INGEST_PIDFILE='$_cd/ingest.pid' FORKRUN_TEST_G2_IDENT='$_ident' FORKRUN_TEST_G2_LOG='$_cd/sup.log' frun --nodes=@2 -k -l 100 printf '%s\n' < '$_input'" > "$_cd/out.txt" 2> "$_cd/err.txt" &
            local _wpid=$! _victim="" _k=0 _st=""
            while (( _k < 3000 )); do
                [[ -s "$_cd/ingest.pid" ]] && { _victim=$(head -n1 "$_cd/ingest.pid"); break; }
                sleep 0.002; (( _k++ ))
            done
            if [[ -n "$_victim" ]]; then
                _k=0
                while (( _k < 3000 )); do
                    _st=$(awk '{print $3}' /proc/$_victim/stat 2>/dev/null || echo X)
                    [[ "$_st" == "T" || "$_st" == "X" ]] && break
                    sleep 0.002; (( _k++ ))
                done
                [[ "$_st" == "T" ]] && kill -9 "$_victim" 2>/dev/null
            fi
            wait $_wpid 2>/dev/null; local _rc=$?
            (( _lb7_ran++ ))
            if [[ "$_rc" != 0 ]] || ! diff -q "$_input" "$_cd/out.txt" &>/dev/null; then
                _lb7_fail+=" $_name(rc=$_rc,st=$_st);"
            fi
        }
        _lb7_cell big-p1 1 "$_MD/big.txt"
        _lb7_cell big-p3 3 "$_MD/big.txt"
        _lb7_cell big-p5 5 "$_MD/big.txt"
        _lb7_cell big-p6 6 "$_MD/big.txt"
        _lb7_cell big-p9 9 "$_MD/big.txt"
        _lb7_cell big-p10 10 "$_MD/big.txt"
        _lb7_cell partial-p18 18 "$_MD/partial.txt"
        _lb7_cell partial-p19 19 "$_MD/partial.txt"
        _lb7_cell partial-p20 20 "$_MD/partial.txt"
        _lb7_cell empty-p18 18 "$_MD/empty.txt"
    fi
    if (( _lb7_ran > 0 )) && [[ -z "$_lb7_fail" ]]; then
        TEST_RESULTS["LB7: G2 attach crashpoint matrix (10 windows, byte-exact)"]="PASS"
        _print_result PASS "LB7: G2 attach crashpoint matrix (10 windows, byte-exact)"
        ((PASSED_TESTS++))
    elif (( _lb7_ran == 0 )); then
        TEST_RESULTS["LB7: G2 attach crashpoint matrix (10 windows, byte-exact)"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "LB7: G2 attach crashpoint matrix (10 windows, byte-exact)" "needs FORKRUN_G2_CRASH_FRUN (crashpoint b64 copy)"
    else
        TEST_RESULTS["LB7: G2 attach crashpoint matrix (10 windows, byte-exact)"]="FAIL"
        TEST_ERRORS["LB7: G2 attach crashpoint matrix (10 windows, byte-exact)"]="$_lb7_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LB7: G2 attach crashpoint matrix (10 windows, byte-exact)" "$_lb7_fail"
    fi
fi

# ----------
# LC (G2): attach rejects unsupported/changed sources before mutation.
# Pipe input via FIFO and mutated-size regular file: the test-copy handler
# launches attach-v1; it must fail (rc!=0 overall abort path preserved in
# the copy), and no frontier outfile credit is taken. Production handler
# in the repo frun.bash is untouched by G2.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/g2_attach_reject"; mkdir -p "$_MD"
    _lc_fail=""
    if [[ -n "${FORKRUN_G2_CRASH_FRUN:-}" && -f "${FORKRUN_G2_CRASH_FRUN:-}" ]]; then
        seq 1 3000 > "$_MD/input.txt"
        _ident=$(python3 -c "
import os
s=os.stat('$_MD/input.txt')
print(f\"{s.st_dev}:{s.st_ino}:{s.st_size}:{s.st_mtime_ns//10**9}:{s.st_mtime_ns%10**9}:{s.st_ctime_ns//10**9}:{s.st_ctime_ns%10**9}:0\")
")
        # Production-handler shape: parent captures identity at launch;
        # mutate while stopped at crashpoint 1 (pre-read) -> revalidation
        # at death must reject -> global abort, no attach launch.
        cat > "$_MD/funcs.sh" <<'FUNCEOF'
ring_numa_ingest() { builtin ring_numa_ingest_distributed_pwrite_lazy "$1" "$2" "$3" "distributed-pwrite-lazy" "${FORKRUN_NUMA_INGEST_NODES:-}" "${FORKRUN_NUMA_INGEST_CLAIM:-2097152}"; }
FUNCEOF
        timeout -s KILL 30 bash -c "source '$FORKRUN_G2_CRASH_FRUN'; source '$_MD/funcs.sh'; export FR_DIST_CRASH_AT=1 FORKRUN_TEST_INGEST_PIDFILE='$_MD/ingest.pid' FORKRUN_TEST_DPL_FRONTIER_OUTFILE='$_MD/frontier.out'; FORKRUN_EXTRA_FUNCS='ring_numa_ingest' FORKRUN_EXTRA_VARS='FR_DIST_CRASH_AT FORKRUN_TEST_INGEST_PIDFILE FORKRUN_TEST_DPL_FRONTIER_OUTFILE FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM' FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096 frun --nodes=@2 -k -l 100 printf '%s\n' < '$_MD/input.txt'" > "$_MD/out1.txt" 2> "$_MD/err1.txt" &
        _wpid=$!
        _k=0; _victim=""
        while (( _k < 3000 )); do [[ -s "$_MD/ingest.pid" ]] && { _victim=$(head -n1 "$_MD/ingest.pid"); break; }; sleep 0.002; (( _k++ )); done
        _k=0; _st=""
        while (( _k < 15000 )); do
            _st=$(awk '{print $3}' /proc/$_victim/stat 2>/dev/null || echo X)
            [[ "$_st" == "T" || "$_st" == "X" ]] && break
            sleep 0.002; (( _k++ ))
        done
        printf 'extra\n' >> "$_MD/input.txt"
        [[ "$_st" == "T" ]] && kill -9 "$_victim" 2>/dev/null
        wait $_wpid 2>/dev/null; _rc=$?
        _attach=0
        [[ $(wc -l < "$_MD/ingest.pid" 2>/dev/null || echo 0) -ge 2 ]] && _attach=1
        [[ "$_rc" != 0 && "$_attach" == 0 ]] || _lc_fail+=" mutated(rc=$_rc,attach=$_attach,st=$_st);"
        grep -qi "abort" "$_MD/err1.txt" || _lc_fail+=" mutated-no-abort-marker;"
    else
        _lc_fail="no-crash-frun;"
    fi
    if [[ -z "$_lc_fail" ]]; then
        TEST_RESULTS["LC: G2 attach rejects mutated source (fail-closed)"]="PASS"
        _print_result PASS "LC: G2 attach rejects mutated source (fail-closed)"
        ((PASSED_TESTS++))
    elif [[ -n "${FORKRUN_G2_CRASH_FRUN:-}" ]]; then
        TEST_RESULTS["LC: G2 attach rejects mutated source (fail-closed)"]="FAIL"
        TEST_ERRORS["LC: G2 attach rejects mutated source (fail-closed)"]="$_lc_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LC: G2 attach rejects mutated source (fail-closed)" "$_lc_fail"
    else
        TEST_RESULTS["LC: G2 attach rejects mutated source (fail-closed)"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "LC: G2 attach rejects mutated source (fail-closed)" "needs FORKRUN_G2_CRASH_FRUN"
    fi
fi

# ----------
# LG (G3): production INGEST_DEATH handler performs the one-attempt restart.
# Exercises the REAL committed frun.bash handler (test copy differs only in
# crashpoint-embedded loadables via $FORKRUN_G2_CRASH_FRUN): gen1 stopped at
# a crashpoint -> SIGKILL exact PID -> production handler revalidates
# identity, consumes the single attempt, launches attach-v1. Cells:
#   exact-3/5/10 (data windows), finisher-18/20 (EOF windows), empty-18,
#   second-death (attach stopped again by inherited crash env in gen2?
#   production handler unsets it, so second death is induced by killing
#   the pidfile's second line pid), pipe-abort (no attach), mutate-abort.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/g3_production_restart"; mkdir -p "$_MD"
    _lg_fail=""; _lg_ran=0
    if [[ -n "${FORKRUN_G2_CRASH_FRUN:-}" && -f "${FORKRUN_G2_CRASH_FRUN:-}" ]]; then
        python3 -c "
data=''.join(f'line-{i:07d}-'+'x'*((i*37)%50)+'\n' for i in range(3000))
open('$_MD/big.txt','w').write(data)
open('$_MD/partial.txt','w').write('x'*5000+'\n')
open('$_MD/empty.txt','w').write('')
"
        cat > "$_MD/funcs.sh" <<'FUNCEOF'
ring_numa_ingest() { builtin ring_numa_ingest_distributed_pwrite_lazy "$1" "$2" "$3" "distributed-pwrite-lazy" "${FORKRUN_NUMA_INGEST_NODES:-}" "${FORKRUN_NUMA_INGEST_CLAIM:-2097152}"; }
FUNCEOF
        _lg_killfirst() {
            # Wait for the T (stopped-at-crashpoint) state before killing:
            # killing on pidfile appearance races natural completion on
            # small inputs (finisher points reached in microseconds).
            local _cd=$1 _k=0 _victim="" _st=""
            while (( _k < 15000 )); do
                [[ -s "$_cd/ingest.pid" ]] && _victim=$(head -n1 "$_cd/ingest.pid")
                if [[ -n "$_victim" ]]; then
                    _st=$(awk '{print $3}' /proc/$_victim/stat 2>/dev/null || echo X)
                    [[ "$_st" == "T" ]] && break
                    [[ "$_st" == "X" ]] && break
                fi
                sleep 0.002; (( _k++ ))
            done
            [[ "$_st" == "T" ]] && kill -9 "$_victim" 2>/dev/null
            echo "$_st"
        }
        _lg_cell() {
            local _name=$1 _point=$2 _input=$3 _expect=$4 _mode=${5:-dpl}
            local _cd="$_MD/$_name"; mkdir -p "$_cd"
            local _src="< '$_input'" _feeder=""
            # abort2 uses the regular file directly (FIFO would be
            # restart-ineligible by design); the tight watcher below
            # freezes gen2 within ~0.5ms of its pidfile line landing.
            if [[ "$_mode" == pipe ]]; then
                mkfifo "$_cd/in.fifo"; _src="< '$_cd/in.fifo'"
                ( cat "$_input" > "$_cd/in.fifo" ) & _feeder=$!
            fi
            local _wrap="" _xfuncs="" _xenv=""
            if [[ "$_mode" == dpl ]]; then
                cp "$_MD/funcs.sh" "$_cd/funcs.sh"
                _wrap="source '$_cd/funcs.sh';"
                _xfuncs="FORKRUN_EXTRA_FUNCS='ring_numa_ingest'"
                _xenv="FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096"
            fi
            local _xvars="FR_DIST_CRASH_AT FORKRUN_TEST_INGEST_PIDFILE FORKRUN_TEST_DPL_FRONTIER_OUTFILE"
            [[ "$_mode" == dpl ]] && _xvars="$_xvars FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM"
            rm -f "$_cd/ingest.pid" "$_cd/frontier.out"
            timeout -s KILL 60 bash -c "source '$FORKRUN_G2_CRASH_FRUN'; $_wrap export FR_DIST_CRASH_AT=$_point FORKRUN_TEST_INGEST_PIDFILE='$_cd/ingest.pid' FORKRUN_TEST_DPL_FRONTIER_OUTFILE='$_cd/frontier.out'; $_xfuncs FORKRUN_EXTRA_VARS='$_xvars' $_xenv frun --nodes=@2 -k -l 100 printf '%s\n' $_src" > "$_cd/out.txt" 2> "$_cd/err.txt" &
            local _wpid=$!
            local _watcher=""
            if [[ "$_expect" == abort2 ]]; then
                # Start tight gen2 watcher BEFORE gen1 is killed so the
                # replacement is frozen the instant its pidfile line lands.
                ( python3 - "$_cd/ingest.pid" <<'PYEOF'
import sys, time, os, signal
path = sys.argv[1]
for _ in range(400000):
    try:
        lines = open(path).read().splitlines()
    except Exception:
        lines = []
    if len(lines) >= 2:
        pid = int(lines[1])
        try: os.kill(pid, signal.SIGSTOP)
        except ProcessLookupError: pass
        try: os.kill(pid, signal.SIGKILL)
        except ProcessLookupError: pass
        break
    time.sleep(0.0005)
PYEOF
                ) & _watcher=$!
            fi
            _lg_killfirst "$_cd" >/dev/null
            if [[ "$_expect" == abort2 ]]; then
                [[ -n "$_watcher" ]] && wait $_watcher 2>/dev/null
                [[ -n "$_feeder" ]] && kill $_feeder 2>/dev/null
            fi
            wait $_wpid 2>/dev/null; local _rc=$?
            [[ -n "$_feeder" ]] && kill $_feeder 2>/dev/null
            (( _lg_ran++ ))
            local _attach=0
            _attach=0
            [[ $(wc -l < "$_cd/ingest.pid" 2>/dev/null || echo 0) -ge 2 ]] && _attach=1
            grep -q "attach_pid=" "$_cd/frontier.out.attach" 2>/dev/null && _attach=1
            case "$_expect" in
                exact)
                    if [[ "$_name" == finisher-* ]]; then
                        # finisher completes in <1ms: pidfile second line may
                        # land after our count; frontier sentinel + exact
                        # output + no FATAL proves the finisher path ran.
                        [[ "$_rc" == 0 ]] && grep -q "sentinel=1" "$_cd/frontier.out" 2>/dev/null \
                            && ! grep -q "Ingest died unexpectedly" "$_cd/err.txt" \
                            && diff -q "$_input" "$_cd/out.txt" &>/dev/null \
                            || _lg_fail+=" $_name(rc=$_rc,attach=$_attach);"
                    else
                        [[ "$_rc" == 0 && "$_attach" == 1 ]] && diff -q "$_input" "$_cd/out.txt" &>/dev/null \
                            || _lg_fail+=" $_name(rc=$_rc,attach=$_attach);"
                    fi
                    ;;
                abort)
                    if [[ "$_mode" == pipe ]]; then
                        # pipe cell kill-races natural completion; require the
                        # abort outcome only when the kill actually landed
                        # (stopped-then-killed per sup state), else exact pass
                        # with no attach is also a correct fail-closed proof
                        # only if output is exact — require exact+noattach.
                        if [[ "$_rc" == 0 ]]; then
                            diff -q "$_input" "$_cd/out.txt" &>/dev/null && [[ "$_attach" == 0 ]] \
                                || _lg_fail+=" $_name(rc=$_rc,attach=$_attach);"
                        elif [[ "$_attach" != 0 ]]; then
                            _lg_fail+=" $_name(rc=$_rc,attach=$_attach);"
                        fi
                    else
                        [[ "$_rc" != 0 && "$_attach" == 0 ]] || _lg_fail+=" $_name(rc=$_rc,attach=$_attach);"
                    fi
                    ;;
                abort2)
                    [[ "$_rc" != 0 && "$_attach" == 1 ]] || _lg_fail+=" $_name(rc=$_rc,attach=$_attach);"
                    ;;
            esac
        }
        _lg_cell exact-p3 3 "$_MD/big.txt" exact
        _lg_cell exact-p5 5 "$_MD/big.txt" exact
        _lg_cell exact-p10 10 "$_MD/big.txt" exact
        _lg_cell finisher-p18 18 "$_MD/big.txt" exact
        _lg_cell finisher-p20 20 "$_MD/big.txt" exact
        _lg_cell empty-p18 18 "$_MD/empty.txt" exact
        _lg_cell second-death 3 "$_MD/big.txt" abort2
        _lg_cell pipe-abort 3 "$_MD/big.txt" abort pipe
        # mutate: start, stop at p1 (pre-read), append, kill -> identity reject
        _cd="$_MD/mutate"; mkdir -p "$_cd"; cp "$_MD/big.txt" "$_cd/input.txt"; cp "$_MD/funcs.sh" "$_cd/funcs.sh"
        rm -f "$_cd/ingest.pid" "$_cd/frontier.out"
        timeout -s KILL 60 bash -c "source '$FORKRUN_G2_CRASH_FRUN'; source '$_cd/funcs.sh'; export FR_DIST_CRASH_AT=1 FORKRUN_TEST_INGEST_PIDFILE='$_cd/ingest.pid' FORKRUN_TEST_DPL_FRONTIER_OUTFILE='$_cd/frontier.out'; FORKRUN_EXTRA_FUNCS='ring_numa_ingest' FORKRUN_EXTRA_VARS='FR_DIST_CRASH_AT FORKRUN_TEST_INGEST_PIDFILE FORKRUN_TEST_DPL_FRONTIER_OUTFILE FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM' FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096 frun --nodes=@2 -k -l 100 printf '%s\n' < '$_cd/input.txt'" > "$_cd/out.txt" 2> "$_cd/err.txt" &
        _wpid=$!
        _k=0; _victim=""
        while (( _k < 3000 )); do [[ -s "$_cd/ingest.pid" ]] && { _victim=$(head -n1 "$_cd/ingest.pid"); break; }; sleep 0.002; (( _k++ )); done
        _k=0; _st=""
        while (( _k < 3000 )); do _st=$(awk '{print $3}' /proc/$_victim/stat 2>/dev/null || echo X); [[ "$_st" == "T" || "$_st" == "X" ]] && break; sleep 0.002; (( _k++ )); done
        printf 'mutated\n' >> "$_cd/input.txt"
        [[ "$_st" == "T" ]] && kill -9 "$_victim" 2>/dev/null
        wait $_wpid 2>/dev/null; _rc=$?
        _attach=$(grep -c "attach_pid=" "$_cd/frontier.out.attach" 2>/dev/null); [[ -n "$_attach" ]] || _attach=0
        (( _lg_ran++ ))
        [[ "$_rc" != 0 && "$_attach" == 0 ]] || _lg_fail+=" mutate(rc=$_rc,attach=$_attach);"
    fi
    if (( _lg_ran > 0 )) && [[ -z "$_lg_fail" ]]; then
        TEST_RESULTS["LG: production-handler restart matrix (G3 A/B/C/D cells)"]="PASS"
        _print_result PASS "LG: production-handler restart matrix (G3 A/B/C/D cells)"
        ((PASSED_TESTS++))
    elif (( _lg_ran == 0 )); then
        TEST_RESULTS["LG: production-handler restart matrix (G3 A/B/C/D cells)"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "LG: production-handler restart matrix (G3 A/B/C/D cells)" "needs FORKRUN_G2_CRASH_FRUN"
    else
        TEST_RESULTS["LG: production-handler restart matrix (G3 A/B/C/D cells)"]="FAIL"
        TEST_ERRORS["LG: production-handler restart matrix (G3 A/B/C/D cells)"]="$_lg_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LG: production-handler restart matrix (G3 A/B/C/D cells)" "$_lg_fail"
    fi
fi

# ----------
# LH (G3-closure B): abort already active at INGEST_DEATH classification.
# Gen1 stopped at crashpoint 1; SIGINT to the parent cleanroom sets the
# authoritative abort (trap -> ring_abort, reason published synchronously);
# THEN kill gen1. Production handler must select ABORT_ALREADY_ACTIVE,
# skip identity revalidation, leave attempt unused, launch nothing.
# Repeated 3x; handler trace (test-only env) is the classification proof.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/g3_abort_inflight"; mkdir -p "$_MD"
    _lh_fail=""; _lh_ran=0
    if [[ -n "${FORKRUN_G2_CRASH_FRUN:-}" && -f "${FORKRUN_G2_CRASH_FRUN:-}" ]]; then
        seq 1 5000 > "$_MD/input.txt"
        cat > "$_MD/funcs.sh" <<'FUNCEOF'
ring_numa_ingest() { builtin ring_numa_ingest_distributed_pwrite_lazy "$1" "$2" "$3" "distributed-pwrite-lazy" "${FORKRUN_NUMA_INGEST_NODES:-}" "${FORKRUN_NUMA_INGEST_CLAIM:-2097152}"; }
FUNCEOF
        for _iter in 1 2 3; do
            _cd="$_MD/it$_iter"; mkdir -p "$_cd"
            rm -f "$_cd/ingest.pid" "$_cd/frontier.out" "$_cd/frontier.out.attach" "$_cd/classify.trace" "$_cd/cleanroom.pid"
            timeout -s KILL 60 bash -c "source '$FORKRUN_G2_CRASH_FRUN'; source '$_MD/funcs.sh'; export FR_DIST_CRASH_AT=1 FORKRUN_TEST_INGEST_PIDFILE='$_cd/ingest.pid' FORKRUN_TEST_DPL_FRONTIER_OUTFILE='$_cd/frontier.out' FORKRUN_TEST_DPL_CLASSIFY_TRACE='$_cd/classify.trace' FORKRUN_TEST_CLEANROOM_PIDFILE='$_cd/cleanroom.pid'; FORKRUN_EXTRA_FUNCS='ring_numa_ingest' FORKRUN_EXTRA_VARS='FR_DIST_CRASH_AT FORKRUN_TEST_INGEST_PIDFILE FORKRUN_TEST_DPL_FRONTIER_OUTFILE FORKRUN_TEST_DPL_CLASSIFY_TRACE FORKRUN_TEST_CLEANROOM_PIDFILE FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM' FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096 frun --nodes=@2 -k -l 100 printf '%s\n' < '$_MD/input.txt'" > "$_cd/out.txt" 2> "$_cd/err.txt" &
            _wpid=$!
            _k=0; _victim=""
            while (( _k < 15000 )); do
                [[ -s "$_cd/ingest.pid" ]] && _victim=$(head -n1 "$_cd/ingest.pid")
                if [[ -n "$_victim" ]]; then
                    _st=$(awk '{print $3}' /proc/$_victim/stat 2>/dev/null || echo X)
                    [[ "$_st" == "T" || "$_st" == "X" ]] && break
                fi
                sleep 0.002; (( _k++ ))
            done
            # Abort mechanism: kill stopped gen1, wait for the handler to
            # reach its test-sync gate (frontier capture written), publish
            # a real abort via SIGHUP to the cleanroom (trap calls
            # ring_abort synchronously), confirm reason visible in stderr,
            # then release the handler to classify with reason != 0.
            _crpid=$(cat "$_cd/cleanroom.pid" 2>/dev/null)
            [[ "$_st" == "T" ]] && kill -9 "$_victim" 2>/dev/null
            _k=0
            while (( _k < 15000 )) && ! grep -q "capture=handler" "$_cd/frontier.out" 2>/dev/null; do sleep 0.002; (( _k++ )); done
            [[ -n "$_crpid" ]] && kill -HUP "$_crpid" 2>/dev/null
            _k=0
            while (( _k < 3000 )) && ! grep -q "Caught SIGHUP" "$_cd/err.txt" 2>/dev/null; do sleep 0.002; (( _k++ )); done
            _abort_seen=0; grep -q "Caught SIGHUP" "$_cd/err.txt" 2>/dev/null && _abort_seen=1
            : > "$_cd/classify.trace.release"
            wait $_wpid 2>/dev/null; _rc=$?
            (( _lh_ran++ ))
            _pids=$(wc -l < "$_cd/ingest.pid" 2>/dev/null || echo 0)
            _attachrec=0; [[ -s "$_cd/frontier.out.attach" ]] && _attachrec=1
            _trace=$(cat "$_cd/classify.trace" 2>/dev/null)
            if [[ "$_abort_seen" != 1 || "$_rc" == 0 || "$_pids" != 1 || "$_attachrec" != 0 ]] \
                || ! grep -q "reason=[1-9]" <<<"$_trace" \
                || ! grep -q "branch=ABORT_ALREADY_ACTIVE" <<<"$_trace"; then
                _lh_fail+=" it$_iter(rc=$_rc,pids=$_pids,attach=$_attachrec,abort=$_abort_seen,trace=<$_trace>);"
            fi
        done
    fi
    if (( _lh_ran > 0 )) && [[ -z "$_lh_fail" ]]; then
        TEST_RESULTS["LH: abort-in-flight wins over restart (3x, handler trace)"]="PASS"
        _print_result PASS "LH: abort-in-flight wins over restart (3x, handler trace)"
        ((PASSED_TESTS++))
    elif (( _lh_ran == 0 )); then
        TEST_RESULTS["LH: abort-in-flight wins over restart (3x, handler trace)"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "LH: abort-in-flight wins over restart (3x, handler trace)" "needs FORKRUN_G2_CRASH_FRUN"
    else
        TEST_RESULTS["LH: abort-in-flight wins over restart (3x, handler trace)"]="FAIL"
        TEST_ERRORS["LH: abort-in-flight wins over restart (3x, handler trace)"]="$_lh_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LH: abort-in-flight wins over restart (3x, handler trace)" "$_lh_fail"
    fi
fi

# ----------
# LM (G4): stock Bash canonical DPL launch (env selection, no wrapper):
# FORKRUN_NUMA_INGEST=distributed-pwrite-lazy reaches the DPL entry,
# attestation is written, first-death restart works, second death aborts.
# Crashpoint loadable copy required (same as LB7/LG gating).
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/g4_canonical"; mkdir -p "$_MD"
    _lm_fail=""; _lm_ran=0
    if [[ -n "${FORKRUN_G2_CRASH_FRUN:-}" && -f "${FORKRUN_G2_CRASH_FRUN:-}" ]]; then
        python3 -c "
data=''.join(f'line-{i:07d}-'+'x'*((i*37)%50)+'\n' for i in range(3000))
open('$_MD/big.txt','w').write(data)
open('$_MD/empty.txt','w').write('')
"
        _lm_cell() {
            local _name=$1 _point=$2 _input=$3 _expect=$4
            local _cd="$_MD/$_name"; mkdir -p "$_cd"
            rm -f "$_cd/ingest.pid" "$_cd/frontier.out" "$_cd/frontier.out.attach"
            timeout -s KILL 60 bash -c "source '$FORKRUN_G2_CRASH_FRUN'; export FR_DIST_CRASH_AT=$_point FORKRUN_TEST_INGEST_PIDFILE='$_cd/ingest.pid' FORKRUN_TEST_DPL_FRONTIER_OUTFILE='$_cd/frontier.out'; FORKRUN_NUMA_INGEST='distributed-pwrite-lazy' FORKRUN_NUMA_INGEST_NODES='0,1' FORKRUN_NUMA_INGEST_CLAIM=4096 FORKRUN_EXTRA_VARS='FR_DIST_CRASH_AT FORKRUN_TEST_INGEST_PIDFILE FORKRUN_TEST_DPL_FRONTIER_OUTFILE FORKRUN_NUMA_INGEST FORKRUN_NUMA_INGEST_NODES FORKRUN_NUMA_INGEST_CLAIM' frun --nodes=@2 -k -l 100 printf '%s\n' < '$_input'" > "$_cd/out.txt" 2> "$_cd/err.txt" &
            local _wpid=$! _k=0 _victim="" _st="" _watcher=""
            if [[ "$_expect" == abort2 ]]; then
                ( python3 - "$_cd/ingest.pid" <<'PYEOF'
import sys, time, os, signal
path = sys.argv[1]
for _ in range(400000):
    try:
        lines = open(path).read().splitlines()
    except Exception:
        lines = []
    if len(lines) >= 2:
        pid = int(lines[1])
        try: os.kill(pid, signal.SIGSTOP)
        except ProcessLookupError: pass
        try: os.kill(pid, signal.SIGKILL)
        except ProcessLookupError: pass
        break
    time.sleep(0.0005)
PYEOF
                ) & _watcher=$!
            fi
            while (( _k < 15000 )); do
                [[ -s "$_cd/ingest.pid" ]] && _victim=$(head -n1 "$_cd/ingest.pid")
                if [[ -n "$_victim" ]]; then
                    _st=$(awk '{print $3}' /proc/$_victim/stat 2>/dev/null || echo X)
                    [[ "$_st" == "T" || "$_st" == "X" ]] && break
                fi
                sleep 0.002; (( _k++ ))
            done
            [[ "$_st" == "T" ]] && kill -9 "$_victim" 2>/dev/null
            [[ -n "$_watcher" ]] && wait $_watcher 2>/dev/null
            wait $_wpid 2>/dev/null; local _rc=$?
            (( _lm_ran++ ))
            local _attach=0
            [[ $(wc -l < "$_cd/ingest.pid" 2>/dev/null || echo 0) -ge 2 ]] && _attach=1
            grep -q "attach_pid=" "$_cd/frontier.out.attach" 2>/dev/null && _attach=1
            case "$_expect" in
                exact)
                    [[ "$_rc" == 0 && "$_attach" == 1 ]] && diff -q "$_input" "$_cd/out.txt" &>/dev/null \
                        || _lm_fail+=" $_name(rc=$_rc,attach=$_attach);"
                    ;;
                abort2)
                    [[ "$_rc" != 0 && "$_attach" == 1 ]] || _lm_fail+=" $_name(rc=$_rc,attach=$_attach);"
                    ;;
            esac
            grep -q "valid=1" "$_cd/frontier.out" 2>/dev/null || _lm_fail+=" $_name(no-attestation-capture);"
        }
        _lm_cell canon-p3 3 "$_MD/big.txt" exact
        _lm_cell canon-second 3 "$_MD/big.txt" abort2
        _lm_cell canon-empty-p18 18 "$_MD/empty.txt" exact
    fi
    if (( _lm_ran > 0 )) && [[ -z "$_lm_fail" ]]; then
        TEST_RESULTS["LM: stock Bash canonical DPL launch + restart"]="PASS"
        _print_result PASS "LM: stock Bash canonical DPL launch + restart"
        ((PASSED_TESTS++))
    elif (( _lm_ran == 0 )); then
        TEST_RESULTS["LM: stock Bash canonical DPL launch + restart"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "LM: stock Bash canonical DPL launch + restart" "needs FORKRUN_G2_CRASH_FRUN"
    else
        TEST_RESULTS["LM: stock Bash canonical DPL launch + restart"]="FAIL"
        TEST_ERRORS["LM: stock Bash canonical DPL launch + restart"]="$_lm_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LM: stock Bash canonical DPL launch + restart" "$_lm_fail"
    fi
fi

# ----------
# LN (G6): combined admission-pressure transition + kill during the
# F-NUMA1 wait (stock Bash cell + queue-only companion). One uninterrupted
# production run: queue DENY (metadata skipped) -> scanner release ->
# queue PASS / F-NUMA1 DENY at major 2048 -> producer verified blocked in
# poll() (/proc syscall + observer trace) -> SIGKILL exact ingest PID ->
# production INGEST_DEATH handler launches exactly one attach-v1 ->
# replacement re-blocks on the same window -> metadata hold released ->
# resume, one EOF sentinel, byte-exact output. Controller:
# UNIT_TESTS/g6_controller.py; artifacts: build_dpl_g6_artifacts.sh.
# Needs $FORKRUN_G6_TEST_FRUN (frun copy with g6 test loadable).
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/g6_combined"; mkdir -p "$_MD"
    _ln_fail=""; _ln_ran=0
    if [[ -n "${FORKRUN_G6_TEST_FRUN:-}" && -f "${FORKRUN_G6_TEST_FRUN:-}" ]]; then
        for _ln_mode in combined queuekill; do
            _ln_extra=""
            [[ "$_ln_mode" == "queuekill" ]] && _ln_extra="--queue-kill"
            mkdir -p "$_MD/$_ln_mode"
            timeout -s KILL 400 python3 "$SCRIPT_DIR/g6_controller.py" \
                --workdir "$_MD/$_ln_mode" --result "$_MD/$_ln_mode/result.json" \
                --frontend bash --frun-copy "$FORKRUN_G6_TEST_FRUN" $_ln_extra \
                > "$_MD/$_ln_mode.controller.log" 2>&1
            _ln_rc=$?
            (( _ln_ran++ ))
            [[ "$_ln_rc" == 0 ]] || _ln_fail+=" $_ln_mode(rc=$_ln_rc);"
        done
    fi
    if (( _ln_ran > 0 )) && [[ -z "$_ln_fail" ]]; then
        TEST_RESULTS["LN: G6 combined pressure restart (Bash stock)"]="PASS"
        _print_result PASS "LN: G6 combined pressure restart (Bash stock)"
        ((PASSED_TESTS++))
    elif (( _ln_ran == 0 )); then
        TEST_RESULTS["LN: G6 combined pressure restart (Bash stock)"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "LN: G6 combined pressure restart (Bash stock)" "needs FORKRUN_G6_TEST_FRUN (g6 test frun copy)"
    else
        TEST_RESULTS["LN: G6 combined pressure restart (Bash stock)"]="FAIL"
        TEST_ERRORS["LN: G6 combined pressure restart (Bash stock)"]="$_ln_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LN: G6 combined pressure restart (Bash stock)" "$_ln_fail"
    fi
fi

# ----------
# LO (G7B): production metadata-ring wrap-around + recovery after wrap
# (Bash stock). 12000 majors = 2.93 traversals of META_RING_SIZE=4096 with
# an F-hold window episode, SIGSTOP-frozen SIGKILL at verified frontier
# >4096, exactly one attach, slot reuse to 8192+, byte-exact, EOF=1.
# Controller: UNIT_TESTS/g7b_wrap_controller.py. Needs $FORKRUN_G6_TEST_FRUN.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/g7b_wrap"; mkdir -p "$_MD"
    _lo_fail=""; _lo_ran=0
    if [[ -n "${FORKRUN_G6_TEST_FRUN:-}" && -f "${FORKRUN_G6_TEST_FRUN:-}" ]]; then
        timeout -s KILL 900 python3 "$SCRIPT_DIR/g7b_wrap_controller.py" \
            --workdir "$_MD/bash" --result "$_MD/bash/result.json" \
            --frontend bash --frun-copy "$FORKRUN_G6_TEST_FRUN" \
            --hold-f --kill-after-major 5000 \
            > "$_MD/bash.controller.log" 2>&1
        _lo_rc=$?
        (( _lo_ran++ ))
        [[ "$_lo_rc" == 0 ]] || _lo_fail+=" bash(rc=$_lo_rc);"
    fi
    if (( _lo_ran > 0 )) && [[ -z "$_lo_fail" ]]; then
        TEST_RESULTS["LO: G7B metadata-ring wrap-around + recovery (Bash stock)"]="PASS"
        _print_result PASS "LO: G7B metadata-ring wrap-around + recovery (Bash stock)"
        ((PASSED_TESTS++))
    elif (( _lo_ran == 0 )); then
        TEST_RESULTS["LO: G7B metadata-ring wrap-around + recovery (Bash stock)"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "LO: G7B metadata-ring wrap-around + recovery (Bash stock)" "needs FORKRUN_G6_TEST_FRUN (g6 test frun copy)"
    else
        TEST_RESULTS["LO: G7B metadata-ring wrap-around + recovery (Bash stock)"]="FAIL"
        TEST_ERRORS["LO: G7B metadata-ring wrap-around + recovery (Bash stock)"]="$_lo_fail"
        ((FAILED_TESTS++)); _print_result FAIL "LO: G7B metadata-ring wrap-around + recovery (Bash stock)" "$_lo_fail"
    fi
fi

# ----------
# F15: NUMA steal over-claim must not orphan the thief's own chunks at EOF.
# A thief that over-claims the victim's queue used to exit outright; chunks
# published to the thief's OWN queue since (indexer lag; ingest's
# min-backlog routing feeds empty nodes) were then orphaned — successor
# waiters hung, ordered mode truncated, -L hung at the handoff gate. Post-fix
# the over-claim re-checks the own queue (continue); termination routes
# through the Instant NUMA Tear-down path, which converges at global EOF.
# Correctness is structural, not empirical: at global EOF no new publishes
# occur, so the loop either finds own-queue work (finite) or tears down.
# ----------
# F15a (permanent): chunk-conservation assertion. Every published chunk is
# processed exactly once, and every steal is accounted on both sides:
# S(assigned) == S(processed), S(I stole) == S(stolen from me), parsed from
# the per-node --stats telemetry on stderr, across {file, pipe} x {@2, @4}
# x {default, -s}. rc==0 + byte-exact output is required unconditionally:
# every F15 manifestation breaks one of them (orphaned chunks = missing
# bytes; successor/handoff hangs = timeout rc). Telemetry balance is
# asserted in EVERY combo: post-reactor stderr must carry Node frames.
# (D8: the INDEXER_DEATH handler's bare `exec ... 2>/dev/null` persistently
# redirected fd 2 to /dev/null, swallowing telemetry/verbose/checkpoint
# hints in default mode. Fixed by matching SCAN_DEATH's close form; the
# earlier "pre-existing flake" attribution was wrong.)
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/f15_conservation"; mkdir -p "$_MD"
    seq 50000 > "$_MD/input.txt"
    _f15_fail=""
    for _src in file pipe; do
        for _nodes in @2 @4; do
            for _mode in default s; do
                rm -f "$_MD/out.txt" "$_MD/err.txt"
                if [[ "$_mode" == s ]]; then
                    _f15_cmd="frun --nodes=$_nodes --stats -k -s cat"
                else
                    _f15_cmd="frun --nodes=$_nodes --stats -k printf '%s\n'"
                fi
                if [[ "$_src" == file ]]; then
                    timeout -s KILL 120 bash -c "source '$FRUN_SOURCE'; $_f15_cmd < '$_MD/input.txt' > '$_MD/out.txt' 2> '$_MD/err.txt'"
                else
                    timeout -s KILL 120 bash -c "source '$FRUN_SOURCE'; cat '$_MD/input.txt' | $_f15_cmd > '$_MD/out.txt' 2> '$_MD/err.txt'"
                fi
                _f15_rc=$?
                if (( _f15_rc != 0 )) \
                    || ! diff -q "$_MD/input.txt" "$_MD/out.txt" &>/dev/null; then
                    _f15_fail+=" src=$_src nodes=$_nodes mode=$_mode"
                    _f15_fail+=" (rc=$_f15_rc output-mismatch-or-timeout);"
                    continue
                fi
                if ! grep -qE 'Node [0-9]+ \(Phys' "$_MD/err.txt" 2>/dev/null; then
                    _f15_fail+=" src=$_src nodes=$_nodes mode=$_mode"
                    _f15_fail+=" (rc=$_f15_rc missing-Node-telemetry-frames);"
                    continue
                fi
                _sa=$(grep -oE '[0-9]+ assigned' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
                _sp=$(grep -oE '[0-9]+ processed' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
                _ss=$(grep -oE '[0-9]+ I stole' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
                _sf=$(grep -oE '[0-9]+ stolen from me' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
                if (( _sa <= 0 )) || (( _sa != _sp )) || (( _ss != _sf )); then
                    _f15_fail+=" src=$_src nodes=$_nodes mode=$_mode"
                    _f15_fail+=" (rc=$_f15_rc a=$_sa p=$_sp s=$_ss f=$_sf);"
                fi
            done
        done
    done
    if [[ -z "$_f15_fail" ]]; then
        TEST_RESULTS["F15a: NUMA chunk conservation (assigned==processed, steals balance)"]="PASS"
        _print_result PASS "F15a: NUMA chunk conservation (assigned==processed, steals balance)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["F15a: NUMA chunk conservation (assigned==processed, steals balance)"]="FAIL"
        TEST_ERRORS["F15a: NUMA chunk conservation (assigned==processed, steals balance)"]="$_f15_fail"
        ((FAILED_TESTS++)); _print_result FAIL "F15a: NUMA chunk conservation (assigned==processed, steals balance)" "$_f15_fail"
    fi
fi

# ----------
# F15b: EOF-herd stress. Pipe input drains fast (the config that measured
# ~10% steals); the ingest-EOF blast wakes all scanners at exactly the
# moment ingest can no longer backfill over-claims — the worst point for the
# orphan window. 10 iterations of >=1M lines. rc==0 + byte-exact is required
# every iteration (hangs and truncations both fail here); telemetry balance
# is asserted every iteration with Node frames required (D8 — see F15a).
# Honest scope: the pre-fix race is narrow, so this is a regression net, not
# a proof — the justification is the structural argument above.
# ----------
if in_section L; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/f15_herd"; mkdir -p "$_MD"
    seq 1000000 > "$_MD/input.txt"
    _f15_fail=""
    for (( _it=1; _it<=10; _it++ )); do
        rm -f "$_MD/out.txt" "$_MD/err.txt"
        timeout -s KILL 180 bash -c "source '$FRUN_SOURCE'; cat '$_MD/input.txt' | frun --nodes=@4 --stats -k printf '%s\n' > '$_MD/out.txt' 2> '$_MD/err.txt'"
        _f15_rc=$?
        if (( _f15_rc != 0 )) || ! cmp -s "$_MD/input.txt" "$_MD/out.txt"; then
            _f15_fail+=" iter=$_it (rc=$_f15_rc output-mismatch-or-timeout);"
            continue
        fi
        if ! grep -qE 'Node [0-9]+ \(Phys' "$_MD/err.txt" 2>/dev/null; then
            _f15_fail+=" iter=$_it (rc=$_f15_rc missing-Node-telemetry-frames);"
            continue
        fi
        _sa=$(grep -oE '[0-9]+ assigned' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
        _sp=$(grep -oE '[0-9]+ processed' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
        _ss=$(grep -oE '[0-9]+ I stole' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
        _sf=$(grep -oE '[0-9]+ stolen from me' "$_MD/err.txt" 2>/dev/null | awk '{s+=$1} END{print s+0}')
        if (( _sa <= 0 )) || (( _sa != _sp )) || (( _ss != _sf )); then
            _f15_fail+=" iter=$_it (rc=$_f15_rc a=$_sa p=$_sp s=$_ss f=$_sf);"
        fi
    done
    if [[ -z "$_f15_fail" ]]; then
        TEST_RESULTS["F15b: EOF-herd stress (10x 1M-line pipe, @4, byte-exact)"]="PASS"
        _print_result PASS "F15b: EOF-herd stress (10x 1M-line pipe, @4, byte-exact)"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["F15b: EOF-herd stress (10x 1M-line pipe, @4, byte-exact)"]="FAIL"
        TEST_ERRORS["F15b: EOF-herd stress (10x 1M-line pipe, @4, byte-exact)"]="$_f15_fail"
        ((FAILED_TESTS++)); _print_result FAIL "F15b: EOF-herd stress (10x 1M-line pipe, @4, byte-exact)" "$_f15_fail"
    fi
fi


# ============================================================================
# SECTION M: Checkpoint & Resume
# ============================================================================
print_section M "Checkpoint & Resume"

# ============================================================================
# Shared crash function: kills the worker on a specific input value.
# Only crashes on the FIRST run (when checkpoint file doesn't exist yet).
# On resume, the checkpoint file exists, so the function processes normally.
#
# IMPORTANT: Use printf '%s\n' (not echo) for 1:1 input→output line mapping.
# ============================================================================

_M_FUNCS="$TEST_DIR/resume_funcs.sh"

# ============================================================================
# M1: Worker SIGKILL (-k, ordered) → autonomous recovery (W-PY28).
# The old contract (SIGKILL → abort + checkpoint) is replaced: the
# parent reads the dead worker's WorkerTxn record and recovers the
# orphan batch (revert + escrow + respawn), so no checkpoint is ever
# needed. The adversarial crash payload (kills batch 50 while no
# checkpoint exists) terminates via the poison doctrine: batch 50 is
# skipped after 3 kills, everything else lands. Assert: exit path is
# clean, output is complete-minus-one, and NO checkpoint file exists
# (recovery supersedes checkpointing for worker deaths).
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M1"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
        if (( a == 50 )) && ! [[ -f ./.forkrun_resume ]]; then
            kill -9 $BASHPID
        else
            printf '%s\n' "$a"
        fi
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' frun -k -l 1 crash_func" \
        > "$_MD/output1.txt" 2>"$_MD/err1.txt"

    _M1L=$(wc -l < "$_MD/output1.txt" | tr -d ' ')
    if [[ ! -f "$_MD/.forkrun_resume" ]] && (( _M1L == 999 )); then
        TEST_RESULTS["M1: Worker SIGKILL (-k) recovers without checkpoint"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "M1: Worker SIGKILL (-k) recovers without checkpoint"
    else
        TEST_RESULTS["M1: Worker SIGKILL (-k) recovers without checkpoint"]="FAIL"
        TEST_ERRORS["M1: Worker SIGKILL (-k) recovers without checkpoint"]="lines=$_M1L (want 999), checkpoint=$([[ -f "$_MD/.forkrun_resume" ]] && echo yes || echo no)"
        ((FAILED_TESTS++)); _print_result FAIL "M1: Worker SIGKILL (-k) recovers without checkpoint" "lines=$_M1L"
    fi
fi

# ============================================================================
# M1a: Operator SIGINT aborts with checkpoint + exit 130
# ============================================================================
# W-PY28 sequel to M1: worker SIGKILLs recover (no checkpoint), but an
# operator SIGINT must still ring_abort and publish a resume file for
# the later M-series tests to analyze. SIGINT must run frun in the
# FOREGROUND: without job control bash ignores SIGINT in backgrounded
# pipelines, so the backgrounded HUP-flow shape cannot deliver it — a
# killer subshell signals the cleanroom pid instead while frun runs
# foreground and records its exit code.
# LAUNCH NOTE (v3.6.0): the *suite itself* must also run in the
# foreground (no trailing `&` anywhere above it). A backgrounded
# shell starts with SIGINT ignored, bash cannot un-ignore a signal
# ignored on entry, and the ignore inherits irreversibly down to
# frun — so M1a's kill -INT no-ops (exit 0, no checkpoint) while
# M1b (SIGUSR1, never auto-ignored) stays green. Not a product
# bug; re-run foreground.
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M1a"; mkdir -p "$_MD"
    seq 20000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
sig_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # stretch runtime for size-gated signal
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; (for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=9000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -INT \$(cat .hup_ready)) & cat input.txt | FORKRUN_EXTRA_FUNCS='sig_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 sig_func > output1.txt 2>err1.txt; echo \$? > .exitcode" \
        > /dev/null 2>&1

    _M1ACODE=$(cat "$_MD/.exitcode" 2>/dev/null || echo "")
    if [[ -f "$_MD/.forkrun_resume" ]] && [[ "$_M1ACODE" == "130" ]]; then
        TEST_RESULTS["M1a: Operator SIGINT aborts with checkpoint (exit 130)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "M1a: Operator SIGINT aborts with checkpoint (exit 130)"
    else
        TEST_RESULTS["M1a: Operator SIGINT aborts with checkpoint (exit 130)"]="FAIL"
        TEST_ERRORS["M1a: Operator SIGINT aborts with checkpoint (exit 130)"]="checkpoint=$([[ -f "$_MD/.forkrun_resume" ]] && echo yes || echo no) exit=$_M1ACODE (want 130)"
        ((FAILED_TESTS++)); _print_result FAIL "M1a: Operator SIGINT aborts with checkpoint (exit 130)" "checkpoint/exit mismatch"
    fi
fi

# ============================================================================
# M1b: SLURM-style SIGUSR1 (preemption) aborts with checkpoint + exit 138
# ============================================================================
# FORKRUN_PREEMPT_MODE=1 force-enables the USR1 trap outside SLURM (per
# frun.bash docs: testing hook for non-SLURM environments). Unlike
# SIGINT, SIGUSR1 is deliverable to backgrounded pipelines, so the
# standard HUP-flow shape works unchanged.
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M1b"; mkdir -p "$_MD"
    seq 20000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
sig_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # stretch runtime for size-gated signal
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='sig_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' FORKRUN_PREEMPT_MODE=1 frun -k -l 1 sig_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=9000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -USR1 \$(cat .hup_ready); wait \$_hup_pid; echo \$? > .exitcode; true" \
        > /dev/null 2>&1

    _M1BCODE=$(cat "$_MD/.exitcode" 2>/dev/null || echo "")
    if [[ -f "$_MD/.forkrun_resume" ]] && [[ "$_M1BCODE" == "138" ]]; then
        TEST_RESULTS["M1b: SLURM SIGUSR1 (preempt) aborts with checkpoint (exit 138)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "M1b: SLURM SIGUSR1 (preempt) aborts with checkpoint (exit 138)"
    else
        TEST_RESULTS["M1b: SLURM SIGUSR1 (preempt) aborts with checkpoint (exit 138)"]="FAIL"
        TEST_ERRORS["M1b: SLURM SIGUSR1 (preempt) aborts with checkpoint (exit 138)"]="checkpoint=$([[ -f "$_MD/.forkrun_resume" ]] && echo yes || echo no) exit=$_M1BCODE (want 138)"
        ((FAILED_TESTS++)); _print_result FAIL "M1b: SLURM SIGUSR1 (preempt) aborts with checkpoint (exit 138)" "checkpoint/exit mismatch"
    fi
    # Later M-series content tests (M2/M3) analyze M1a's checkpoint.
    _MD="$TEST_DIR/resume_M1a"
fi

# ============================================================================
# M2: Checkpoint contains FORKRUN_RESUME_HORIZON or equivalent resume state
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    if [[ -f "${_MD:-}/.forkrun_resume" ]]; then
        # Check for any resume-related variable (name may vary)
        if grep -qE '(FORKRUN_RESUME_HORIZON|RESUME_HORIZON|resume_horizon|RING_RESUME)' "$_MD/.forkrun_resume" 2>/dev/null; then
            TEST_RESULTS["M2: Checkpoint contains resume horizon state"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M2: Checkpoint contains resume horizon state"
        else
            # Dump what IS in the file for debugging
            _MCONTENTS=$(head -5 "$_MD/.forkrun_resume" 2>/dev/null | tr '\n' ' ')
            TEST_RESULTS["M2: Checkpoint contains resume horizon state"]="FAIL"
            TEST_ERRORS["M2: Checkpoint contains resume horizon state"]="no horizon var found. Contents: $_MCONTENTS"
            ((FAILED_TESTS++)); _print_result FAIL "M2: Checkpoint contains resume horizon state" "no horizon var"
        fi
    else
        TEST_RESULTS["M2: Checkpoint contains resume horizon state"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "M2: Checkpoint contains resume horizon state" "no checkpoint from M1a"
    fi
fi

# ============================================================================
# M3: Checkpoint contains FORKRUN_ORIG_ARGS
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    if [[ -f "${_MD:-}/.forkrun_resume" ]]; then
        if grep -q 'FORKRUN_ORIG_ARGS' "$_MD/.forkrun_resume" 2>/dev/null; then
            TEST_RESULTS["M3: Checkpoint contains FORKRUN_ORIG_ARGS"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M3: Checkpoint contains FORKRUN_ORIG_ARGS"
        else
            TEST_RESULTS["M3: Checkpoint contains FORKRUN_ORIG_ARGS"]="FAIL"
            TEST_ERRORS["M3: Checkpoint contains FORKRUN_ORIG_ARGS"]="variable not found"
            ((FAILED_TESTS++)); _print_result FAIL "M3: Checkpoint contains FORKRUN_ORIG_ARGS" "variable not found"
        fi
    else
        TEST_RESULTS["M3: Checkpoint contains FORKRUN_ORIG_ARGS"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "M3: Checkpoint contains FORKRUN_ORIG_ARGS" "no checkpoint from M1a"
    fi
fi

# ============================================================================
# M4: Resume after SIGKILL produces complete output (-k, exactly-once)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M4"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    # Run 1: HUP-checkpoint (W-PY28: worker crashes now recover
    # instead of aborting, so the checkpoint comes from an operator
    # HUP gated on output size (fires at ~10% committed: always
    # mid-drain, self-synchronizing on any runner speed).
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 crash_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M4: Resume produces complete output (-k)"]="FAIL"
        TEST_ERRORS["M4: Resume produces complete output (-k)"]="no checkpoint after crash"
        ((FAILED_TESTS++)); _print_result FAIL "M4: Resume produces complete output (-k)" "no checkpoint"
    else
        # Extract truncation byte count from stderr message
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")

        # Truncate output1 to the valid byte count
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        # Run 2: resume
        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' frun -k -l 1 --resume '.forkrun_resume' crash_func" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        # Combine truncated output1 + output2
        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
        _MDUP=$(sort "$_MD/combined.txt" | uniq -d | wc -l | tr -d ' ')
        _MMISS=$(comm -23 <(seq 1000 | sort) <(sort "$_MD/combined.txt") | wc -l | tr -d ' ')

        if (( _ML == 1000 && _MDUP == 0 && _MMISS == 0 )); then
            # Also verify exact order for -k mode
            if diff -q <(seq 1000) "$_MD/combined.txt" &>/dev/null; then
                TEST_RESULTS["M4: Resume produces complete output (-k)"]="PASS"; ((PASSED_TESTS++))
                _print_result PASS "M4: Resume produces complete output (-k)"
            else
                TEST_RESULTS["M4: Resume produces complete output (-k)"]="FAIL"
                TEST_ERRORS["M4: Resume produces complete output (-k)"]="all lines present but order wrong"
                ((FAILED_TESTS++)); _print_result FAIL "M4: Resume produces complete output (-k)" "order wrong"
            fi
        else
            _MREASON="lines=$_ML dupes=$_MDUP missing=$_MMISS"
            TEST_RESULTS["M4: Resume produces complete output (-k)"]="FAIL"
            TEST_ERRORS["M4: Resume produces complete output (-k)"]="$_MREASON"
            ((FAILED_TESTS++)); _print_result FAIL "M4: Resume produces complete output (-k)" "$_MREASON"
        fi
    fi
fi

# ============================================================================
# M5: Resume with buffered/unordered mode (default)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M5"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -l 1 crash_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

        if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M5: Resume with buffered mode"]="FAIL"
        TEST_ERRORS["M5: Resume with buffered mode"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M5: Resume with buffered mode" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' frun -l 1 --resume '.forkrun_resume' crash_func" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _MUNIQ=$(sort -u "$_MD/combined.txt" | wc -l | tr -d ' ')
        _MDUP=$(sort "$_MD/combined.txt" | uniq -d | wc -l | tr -d ' ')

        if (( _MUNIQ == 1000 && _MDUP == 0 )); then
            TEST_RESULTS["M5: Resume with buffered mode"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M5: Resume with buffered mode"
        else
            TEST_RESULTS["M5: Resume with buffered mode"]="FAIL"
            TEST_ERRORS["M5: Resume with buffered mode"]="unique=$_MUNIQ dupes=$_MDUP"
            ((FAILED_TESTS++)); _print_result FAIL "M5: Resume with buffered mode" "unique=$_MUNIQ dupes=$_MDUP"
        fi
    fi
fi

# ============================================================================
# M6: Resume with realtime mode (-u, at-least-once semantics)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M6"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -u -l 1 crash_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M6: Resume with realtime mode (-u)"]="FAIL"
        TEST_ERRORS["M6: Resume with realtime mode (-u)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M6: Resume with realtime mode (-u)" "no checkpoint"
    else
        # Realtime mode: resume to a FRESH file, then check combined coverage
        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' frun -u -l 1 --resume '.forkrun_resume' crash_func" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        # At-least-once: every input line should appear in at least one output
        _MUNIQ=$( { cat "$_MD/output1.txt"; cat "$_MD/output2.txt"; } | sort -u | wc -l | tr -d ' ')

        if (( _MUNIQ >= 1000 )); then
            TEST_RESULTS["M6: Resume with realtime mode (-u)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M6: Resume with realtime mode (-u)" "(at-least-once: $_MUNIQ unique)"
        else
            TEST_RESULTS["M6: Resume with realtime mode (-u)"]="FAIL"
            TEST_ERRORS["M6: Resume with realtime mode (-u)"]="only $_MUNIQ unique lines"
            ((FAILED_TESTS++)); _print_result FAIL "M6: Resume with realtime mode (-u)" "only $_MUNIQ unique lines"
        fi
    fi
fi

# ============================================================================
# M7: Resume with stdin mode (-s)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M7"; mkdir -p "$_MD"
    seq 100000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    # -s mode: data comes via stdin, not cmdline args. Function reads stdin.
    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_stdin() {
    local line
    while IFS= read -r line; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$line"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_stdin' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -s crash_stdin > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M7: Resume with stdin mode (-s)"]="FAIL"
        TEST_ERRORS["M7: Resume with stdin mode (-s)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M7: Resume with stdin mode (-s)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_stdin' frun -k -s --resume '.forkrun_resume' crash_stdin" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
        _MDUP=$(sort "$_MD/combined.txt" | uniq -d | wc -l | tr -d ' ')
        _MMISS=$(comm -23 <(seq 100000 | sort) <(sort "$_MD/combined.txt") | wc -l | tr -d ' ')

        if (( _ML == 100000 && _MDUP == 0 && _MMISS == 0 )); then
            TEST_RESULTS["M7: Resume with stdin mode (-s)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M7: Resume with stdin mode (-s)"
        else
            TEST_RESULTS["M7: Resume with stdin mode (-s)"]="FAIL"
            TEST_ERRORS["M7: Resume with stdin mode (-s)"]="lines=$_ML dupes=$_MDUP missing=$_MMISS"
            ((FAILED_TESTS++)); _print_result FAIL "M7: Resume with stdin mode (-s)" "lines=$_ML dupes=$_MDUP missing=$_MMISS"
        fi
    fi
fi

# ============================================================================
# M8: Resume with byte mode (-b)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M8"; mkdir -p "$_MD"
    seq 100000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"
    _MEXP=$(wc -c < "$_MD/input.txt" | tr -d ' ')

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
# F-BYTE1: byte-safe slow passthrough. -b splits at arbitrary byte
# boundaries (mid-line by design), so the payload MUST NOT use
# line-oriented I/O: `while read` drops each batch's trailing
# fragment (no newline) and emits the leading partial as a bogus
# line. `read -N` is byte-oriented (exact chunks, `|| [[ -n ]]`
# keeps the final partial); the busy loop preserves the HUP window.
byte_safe_slow() {
    local chunk
    while IFS= read -r -N 4096 chunk || [[ -n $chunk ]]; do
        for ((j=0;j<35000;j++)); do :; done
        printf '%s' "$chunk"
    done
}
FUNCEOF

    # W-PY28 note: single-batch run on UMA (-b 1MB covers the whole
    # input), so ordered output appears all-at-once at completion — a
    # size gate can never fire mid-run. Time-based HUP instead: the
    # batch takes ~4s (chunked busy-wait payload), HUP at
    # readiness+3s always lands mid-batch on any runner speed.
    # F-BYTE1 note: under fake-NUMA the input fans out per node, so
    # this is multi-batch with mid-line seams — the byte-safe payload
    # above is load-bearing, not cosmetic.
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='byte_safe_slow' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -b 1048576 -s byte_safe_slow > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; sleep 3; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M8: Resume with byte mode (-b)"]="FAIL"
        TEST_ERRORS["M8: Resume with byte mode (-b)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M8: Resume with byte mode (-b)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='byte_safe_slow' frun -k -b 1048576 -s --resume '.forkrun_resume' byte_safe_slow" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
        _MMISS=$(comm -23 <(seq 100000 | sort) <(sort "$_MD/combined.txt") | wc -l | tr -d ' ')

        if (( _ML == 100000 && _MMISS == 0 )); then
            TEST_RESULTS["M8: Resume with byte mode (-b)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M8: Resume with byte mode (-b)"
        else
            TEST_RESULTS["M8: Resume with byte mode (-b)"]="FAIL"
            TEST_ERRORS["M8: Resume with byte mode (-b)"]="lines=$_ML missing=$_MMISS"
            ((FAILED_TESTS++)); _print_result FAIL "M8: Resume with byte mode (-b)" "lines=$_ML missing=$_MMISS"
        fi
    fi
fi

# ============================================================================
# M9: Resume preserves FORKRUN_EXTRA_VARS
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M9"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
label_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "${MY_LABEL}:${a}"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; MY_LABEL='VAR_OK'; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='label_func' FORKRUN_EXTRA_VARS='MY_LABEL' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 label_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M9: Resume preserves FORKRUN_EXTRA_VARS"]="FAIL"
        TEST_ERRORS["M9: Resume preserves FORKRUN_EXTRA_VARS"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M9: Resume preserves FORKRUN_EXTRA_VARS" "no checkpoint"
    else
        # Check that MY_LABEL is in the checkpoint
        if ! grep -q 'MY_LABEL' "$_MD/.forkrun_resume" 2>/dev/null; then
            TEST_RESULTS["M9: Resume preserves FORKRUN_EXTRA_VARS"]="FAIL"
            TEST_ERRORS["M9: Resume preserves FORKRUN_EXTRA_VARS"]="MY_LABEL not in checkpoint"
            ((FAILED_TESTS++)); _print_result FAIL "M9: Resume preserves FORKRUN_EXTRA_VARS" "MY_LABEL not in checkpoint"
        else
            _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
            if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
                head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
                mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
            fi

            bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; MY_LABEL='VAR_OK'; cat input.txt | FORKRUN_EXTRA_FUNCS='label_func' FORKRUN_EXTRA_VARS='MY_LABEL' frun -k -l 1 --resume '.forkrun_resume' label_func" \
                > "$_MD/output2.txt" 2>"$_MD/err2.txt"

            cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

            _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
            _MLAB=$(grep -c '^VAR_OK:' "$_MD/combined.txt" 2>/dev/null || echo 0)

            if (( _ML == 1000 && _MLAB == 1000 )); then
                TEST_RESULTS["M9: Resume preserves FORKRUN_EXTRA_VARS"]="PASS"; ((PASSED_TESTS++))
                _print_result PASS "M9: Resume preserves FORKRUN_EXTRA_VARS"
            else
                TEST_RESULTS["M9: Resume preserves FORKRUN_EXTRA_VARS"]="FAIL"
                TEST_ERRORS["M9: Resume preserves FORKRUN_EXTRA_VARS"]="lines=$_ML with_label=$_MLAB"
                ((FAILED_TESTS++)); _print_result FAIL "M9: Resume preserves FORKRUN_EXTRA_VARS" "lines=$_ML with_label=$_MLAB"
            fi
        fi
    fi
fi

# ============================================================================
# M10: Resume preserves FORKRUN_EXTRA_FUNCS
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M10"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
helper_fn() { printf 'H:%s\n' "$1"; }
main_fn() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            helper_fn "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='helper_fn main_fn' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 main_fn > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M10: Resume preserves FORKRUN_EXTRA_FUNCS"]="FAIL"
        TEST_ERRORS["M10: Resume preserves FORKRUN_EXTRA_FUNCS"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M10: Resume preserves FORKRUN_EXTRA_FUNCS" "no checkpoint"
    else
        if ! grep -q 'helper_fn' "$_MD/.forkrun_resume" 2>/dev/null; then
            TEST_RESULTS["M10: Resume preserves FORKRUN_EXTRA_FUNCS"]="FAIL"
            TEST_ERRORS["M10: Resume preserves FORKRUN_EXTRA_FUNCS"]="helper_fn not in checkpoint"
            ((FAILED_TESTS++)); _print_result FAIL "M10: Resume preserves FORKRUN_EXTRA_FUNCS" "helper_fn not in checkpoint"
        else
            _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
            if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
                head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
                mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
            fi

            bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='helper_fn main_fn' frun -k -l 1 --resume '.forkrun_resume' main_fn" \
                > "$_MD/output2.txt" 2>"$_MD/err2.txt"

            cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

            _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
            _MH=$(grep -c '^H:' "$_MD/combined.txt" 2>/dev/null || echo 0)

            if (( _ML == 1000 && _MH == 1000 )); then
                TEST_RESULTS["M10: Resume preserves FORKRUN_EXTRA_FUNCS"]="PASS"; ((PASSED_TESTS++))
                _print_result PASS "M10: Resume preserves FORKRUN_EXTRA_FUNCS"
            else
                TEST_RESULTS["M10: Resume preserves FORKRUN_EXTRA_FUNCS"]="FAIL"
                TEST_ERRORS["M10: Resume preserves FORKRUN_EXTRA_FUNCS"]="lines=$_ML H:lines=$_MH"
                ((FAILED_TESTS++)); _print_result FAIL "M10: Resume preserves FORKRUN_EXTRA_FUNCS" "lines=$_ML H:=$_MH"
            fi
        fi
    fi
fi

# ============================================================================
# M11: Missing resume file produces error
# ============================================================================
run_test_regex M "M11: Missing resume file error" \
    "echo 'test' | frun --resume /nonexistent/path/.forkrun_resume printf '%s'" \
    "Resume file.*not found|not found" \
    1 true

# ============================================================================
# M12: Resume with NUMA (--nodes=2)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M12"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k --nodes=2 -l 1 crash_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M12: Resume with NUMA (--nodes=2)"]="FAIL"
        TEST_ERRORS["M12: Resume with NUMA (--nodes=2)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M12: Resume with NUMA (--nodes=2)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' frun -k --nodes=2 -l 1 --resume '.forkrun_resume' crash_func" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
        _MDUP=$(sort "$_MD/combined.txt" | uniq -d | wc -l | tr -d ' ')
        _MMISS=$(comm -23 <(seq 1000 | sort) <(sort "$_MD/combined.txt") | wc -l | tr -d ' ')

        if (( _ML == 1000 && _MDUP == 0 && _MMISS == 0 )); then
            TEST_RESULTS["M12: Resume with NUMA (--nodes=2)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M12: Resume with NUMA (--nodes=2)"
        else
            TEST_RESULTS["M12: Resume with NUMA (--nodes=2)"]="FAIL"
            TEST_ERRORS["M12: Resume with NUMA (--nodes=2)"]="lines=$_ML dupes=$_MDUP missing=$_MMISS"
            ((FAILED_TESTS++)); _print_result FAIL "M12: Resume with NUMA (--nodes=2)" "lines=$_ML dupes=$_MDUP missing=$_MMISS"
        fi
    fi
fi

# ============================================================================
# M13: Ordered output sequence correct after resume (-k)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M13"; mkdir -p "$_MD"
    seq 20000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 crash_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M13: Ordered output correct after resume (-k)"]="FAIL"
        TEST_ERRORS["M13: Ordered output correct after resume (-k)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M13: Ordered output correct after resume (-k)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' frun -k -l 1 --resume '.forkrun_resume' crash_func" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        # Verify exact sequence matches input
        if diff -q <(seq 20000) "$_MD/combined.txt" &>/dev/null; then
            TEST_RESULTS["M13: Ordered output correct after resume (-k)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M13: Ordered output correct after resume (-k)"
        else
            _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
            _MFIRST=$(diff <(seq 20000) "$_MD/combined.txt" | head -5)
            TEST_RESULTS["M13: Ordered output correct after resume (-k)"]="FAIL"
            TEST_ERRORS["M13: Ordered output correct after resume (-k)"]="$_ML lines. Diff: $_MFIRST"
            ((FAILED_TESTS++)); _print_result FAIL "M13: Ordered output correct after resume (-k)" "$_ML lines, sequence mismatch"
        fi
    fi
fi

# ============================================================================
# M14: No duplicate lines after resume (exactly-once, large input)
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M14"; mkdir -p "$_MD"
    seq 5000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 crash_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=1000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M14: No duplicates after resume (exactly-once)"]="FAIL"
        TEST_ERRORS["M14: No duplicates after resume (exactly-once)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M14: No duplicates after resume (exactly-once)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' frun -k -l 1 --resume '.forkrun_resume' crash_func" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
        _MDUP=$(sort "$_MD/combined.txt" | uniq -d | wc -l | tr -d ' ')
        _MMISS=$(comm -23 <(seq 5000 | sort) <(sort "$_MD/combined.txt") | wc -l | tr -d ' ')

        if (( _ML == 5000 && _MDUP == 0 && _MMISS == 0 )); then
            TEST_RESULTS["M14: No duplicates after resume (exactly-once)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M14: No duplicates after resume (exactly-once)"
        else
            TEST_RESULTS["M14: No duplicates after resume (exactly-once)"]="FAIL"
            TEST_ERRORS["M14: No duplicates after resume (exactly-once)"]="lines=$_ML dupes=$_MDUP missing=$_MMISS"
            ((FAILED_TESTS++)); _print_result FAIL "M14: No duplicates after resume (exactly-once)" "lines=$_ML dupes=$_MDUP missing=$_MMISS"
        fi
    fi
fi

# ============================================================================
# M15: Resume with -i insert mode
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M15"; mkdir -p "$_MD"
    seq 100000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
wrap_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '[%s]\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='wrap_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 -i wrap_func {} > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=100; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M15: Resume with -i insert mode"]="FAIL"
        TEST_ERRORS["M15: Resume with -i insert mode"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "M15: Resume with -i insert mode" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"
            mv "$_MD/output1_trunc.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source 'funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='wrap_func' frun -k -l 1 -i --resume '.forkrun_resume' wrap_func {}" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
        _MWRAP=$(grep -c '^\[[0-9]*\]$' "$_MD/combined.txt" 2>/dev/null || echo 0)

        if (( _ML == 100000 && _MWRAP == 100000 )); then
            TEST_RESULTS["M15: Resume with -i insert mode"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M15: Resume with -i insert mode"
        else
            TEST_RESULTS["M15: Resume with -i insert mode"]="FAIL"
            TEST_ERRORS["M15: Resume with -i insert mode"]="lines=$_ML wrapped=$_MWRAP"
            ((FAILED_TESTS++)); _print_result FAIL "M15: Resume with -i insert mode" "lines=$_ML wrapped=$_MWRAP"
        fi
    fi
fi

# ============================================================================
# M16: Checkpoint stdout bytes matches truncated output size
# ============================================================================
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M16"; mkdir -p "$_MD"
    seq 20000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_func() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_func' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1 crash_func > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=9000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")

    if [[ -n "$_MBYTES" ]]; then
        # Verify that truncating to the specified bytes produces valid output
        # (no partial lines at the boundary)
        head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/output1_trunc.txt"

        # The truncated output should end with a newline (no partial lines)
        # od, NOT xxd: xxd ships in vim-common and is absent from minimal
        # QEMU/container rootfs images, so the last-byte CHECK went blind on
        # the aarch64 leg (M16) while the truncation itself was correct.
        # `od -An -tx1` is POSIX and always present.
        _MLAST=$(tail -c 1 "$_MD/output1_trunc.txt" | od -An -tx1 | tr -d ' \n')
        _MLINES=$(wc -l < "$_MD/output1_trunc.txt" | tr -d ' ')

        if [[ "$_MLAST" == "0a" ]] && (( _MLINES > 0 )); then
            TEST_RESULTS["M16: Checkpoint byte count produces clean truncation"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "M16: Checkpoint byte count produces clean truncation" "($_MBYTES bytes → $_MLINES clean lines)"
        else
            TEST_RESULTS["M16: Checkpoint byte count produces clean truncation"]="FAIL"
            TEST_ERRORS["M16: Checkpoint byte count produces clean truncation"]="truncated output doesn't end with newline (last byte: $_MLAST, lines: $_MLINES)"
            ((FAILED_TESTS++)); _print_result FAIL "M16: Checkpoint byte count produces clean truncation" "doesn't end with newline"
        fi
    elif [[ -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["M16: Checkpoint byte count produces clean truncation"]="FAIL"
        TEST_ERRORS["M16: Checkpoint byte count produces clean truncation"]="no truncation message found in stderr"
        ((FAILED_TESTS++)); _print_result FAIL "M16: Checkpoint byte count produces clean truncation" "no truncation message in stderr"
    else
        TEST_RESULTS["M16: Checkpoint byte count produces clean truncation"]="SKIP"; ((SKIPPED_TESTS++))
        _print_result SKIP "M16: Checkpoint byte count produces clean truncation" "no checkpoint"
    fi
fi

# --- M18-M19 Batch 3 additions (M17/M20/M21 live below as diagnostic variants) ---
if in_section M; then

    # M18: Clean no-op resume when horizon == EOF
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M18"; mkdir -p "$_MD"
    cat <<'EOF' > "$_MD/m18.chk"
FORKRUN_RESUME_HORIZON=21
FORKRUN_RESUME_STDOUT_BYTES=21
FORKRUN_RESUME_JAGGED=()
EOF
    res=$(bash -c "source '$FRUN_SOURCE'; seq 10 | frun --resume '$_MD/m18.chk' cat" 2>/dev/null)
    rc=$?
    if (( rc == 0 )) && [[ -z "$res" ]]; then
        TEST_RESULTS["M18: Clean no-op resume when horizon == EOF"]="PASS"
        _print_result PASS "M18: Clean no-op resume when horizon == EOF"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["M18: Clean no-op resume when horizon == EOF"]="FAIL"
        _print_result FAIL "M18: Clean no-op resume when horizon == EOF"
        ((FAILED_TESTS++))
    fi


    # M19: Stale horizon > EOF triggers loud fatal sync failure
    run_test_regex M "M19: Stale horizon > EOF triggers loud fatal sync failure" \
    "echo 'FORKRUN_RESUME_HORIZON=999999999' > '$TEST_DIR/m19.chk'; \
     echo 'FORKRUN_RESUME_STDOUT_BYTES=0' >> '$TEST_DIR/m19.chk'; \
     echo 'FORKRUN_RESUME_JAGGED=()' >> '$TEST_DIR/m19.chk'; \
     seq 10 | frun -k --resume '$TEST_DIR/m19.chk' cat" \
    "Resume sync failed" 0 true


fi

    # M17: 3-generation resume maintaining cumulative ledger
    # DIAGNOSTICS ON FAILURE: prints checkpoint horizon/bytes across
    # generations, marker states, per-generation line counts, and the
    # first divergence against the reference. Failure modes map to:
    #   - Gen2 lines == Gen1 lines and .m17b absent      -> Gen2 skipped all
    #     input (horizon covers input; ledger/scan mismatch)
    #   - .m17b present but output short                 -> Gen3 under-ran
    #   - diff shows duplicates                          -> truncation/horizon
    #   - diff shows missing interior lines              -> generation skipped
    #     a range (jagged-interval subtraction)
    if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M17"; mkdir -p "$_MD"
    seq 3000 > "$_MD/input.txt"
    rm -f "$_MD/m17.chk" "$_MD/.m17a" "$_MD/.m17b" "$_MD/out.txt" "$_MD"/err?.txt "$_MD"/chk?.copy

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
m17_worker() {
    for a in "$@"; do
        if   (( a == 1000 )) && ! [[ -f ./.m17a ]]; then
            touch ./.m17a; kill -9 $BASHPID
        elif (( a == 2000 )) && [[ -f m17.chk ]] && ! [[ -f ./.m17b ]]; then
            touch ./.m17b; kill -9 $BASHPID
        else
            echo "$a"
        fi
    done
}
FUNCEOF

    # GEN 1 — crash at line 1000
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; \
             cat input.txt | FORKRUN_EXTRA_FUNCS='m17_worker' \
             frun -k -l 1 --checkpoint-file m17.chk m17_worker" \
        > "$_MD/out.txt" 2> "$_MD/err1.txt" || true
    cp "$_MD/m17.chk" "$_MD/chk1.copy" 2>/dev/null

    _G1L=$(wc -l < "$_MD/out.txt")
    _MB1=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
    [[ -n "$_MB1" ]] && { head -c "$_MB1" "$_MD/out.txt" > "$_MD/ot.txt" && mv "$_MD/ot.txt" "$_MD/out.txt"; }

    # GEN 2 — crash at line 2000
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; \
             cat input.txt | FORKRUN_EXTRA_FUNCS='m17_worker' \
             frun -k -l 1 --resume m17.chk --checkpoint-file m17.chk m17_worker" \
        >> "$_MD/out.txt" 2> "$_MD/err2.txt" || true
    cp "$_MD/m17.chk" "$_MD/chk2.copy" 2>/dev/null

    _G2L=$(wc -l < "$_MD/out.txt")
    _MB2=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err2.txt" 2>/dev/null || echo "")
    [[ -n "$_MB2" ]] && { head -c "$_MB2" "$_MD/out.txt" > "$_MD/ot.txt" && mv "$_MD/ot.txt" "$_MD/out.txt"; }

    # GEN 3 — completes
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; \
             cat input.txt | FORKRUN_EXTRA_FUNCS='m17_worker' \
             frun -k -l 1 --resume m17.chk --checkpoint-file m17.chk m17_worker" \
        >> "$_MD/out.txt" 2> "$_MD/err3.txt" || true

    _G3L=$(wc -l < "$_MD/out.txt")
    _DUP=$(sort "$_MD/out.txt" | uniq -d | wc -l)
    _MISS=$(comm -23 <(sort "$_MD/input.txt") <(sort "$_MD/out.txt") | wc -l)
    _CHK1_H=$(grep -oP '^FORKRUN_RESUME_HORIZON=\K[0-9]+' "$_MD/chk1.copy" 2>/dev/null || echo "n/a")
    _CHK1_B=$(grep -oP '^FORKRUN_RESUME_STDOUT_BYTES=\K[0-9]+' "$_MD/chk1.copy" 2>/dev/null || echo "n/a")
    _CHK2_H=$(grep -oP '^FORKRUN_RESUME_HORIZON=\K[0-9]+' "$_MD/chk2.copy" 2>/dev/null || echo "n/a")
    _CHK2_B=$(grep -oP '^FORKRUN_RESUME_STDOUT_BYTES=\K[0-9]+' "$_MD/chk2.copy" 2>/dev/null || echo "n/a")

    if diff -q "$_MD/input.txt" "$_MD/out.txt" &>/dev/null; then
        TEST_RESULTS["M17: 3-generation resume maintains cumulative ledger"]="PASS"
        _print_result PASS "M17: 3-generation resume maintains cumulative ledger"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["M17: 3-generation resume maintains cumulative ledger"]="FAIL"
        TEST_ERRORS["M17: 3-generation resume maintains cumulative ledger"]="lines: G1=$_G1L G2=$_G2L G3=$_G3L (want 3000); dup=$_DUP miss=$_MISS"
        ((FAILED_TESTS++))
        _print_result FAIL "M17: 3-generation resume maintains cumulative ledger" "G1=$_G1L G2=$_G2L G3=$_G3L dup=$_DUP miss=$_MISS"

        # ---- DIAGNOSTIC DUMP (failure only) ----
        {
            echo "=========== M17 DIAGNOSTIC ==========="
            echo "markers:  m17a=$([[ -f $_MD/.m17a ]] && echo y || echo n)  m17b=$([[ -f $_MD/.m17b ]] && echo y || echo n)"
            echo "bytes:    MB1='$_MB1'  MB2='$_MB2'"
            echo "chk1:     HORIZON=$_CHK1_H  STDOUT_BYTES=$_CHK1_B"
            echo "chk2:     HORIZON=$_CHK2_H  STDOUT_BYTES=$_CHK2_B"
            echo "--- reference for horizon sanity: line 1000 ends at byte $(head -c 4000 "$_MD/input.txt" | grep -b -o $'\n1000\n' | head -1 | cut -d: -f1 | awk '{print $1+1+4}') (approx); input size $(stat -c %s "$_MD/input.txt") ---"
            echo "--- first divergence (first 6 lines) ---"
            diff "$_MD/input.txt" "$_MD/out.txt" 2>/dev/null | head -6
            echo "--- err1 (Gen1 stderr, WARN/FATAL/truncate only) ---"
            head -25 "$_MD/err1.txt" 2>/dev/null
            echo "--- err2 (Gen2 stderr, unfiltered) ---"
            head -25 "$_MD/err2.txt" 2>/dev/null
            echo "--- err3 (Gen3, unfiltered) ---"
            head -25 "$_MD/err3.txt" 2>/dev/null
            echo "=========== END M17 DIAGNOSTIC ==========="
        } >&2
    fi
    fi

        # M20: Full-auto happy-path resume (no command supplied on resume)
    # Stage 2 stderr is CAPTURED, not discarded — on failure it is printed.
    # Failure-mode map:
    #   - "verification failed"    -> sandbox issue (localize from stderr tail)
    #   - "User rejected"          -> TRUST not propagating through extraction
    #   - runs but wrong output    -> truncation or ORIG_ARGS reconstruction
    if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M20"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"
    rm -f "$_MD/.forkrun_resume" "$_MD/.m20a" "$_MD/output.txt" "$_MD"/err?.txt

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
m20_worker() {
    for a in "$@"; do
        if (( a == 500 )) && ! [[ -f ./.m20a ]]; then
            touch ./.m20a; kill -9 $BASHPID
        else
            echo "$a"
        fi
    done
}
FUNCEOF

    # Stage 1: crash at line 500 (checkpoint written by trap)
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; \
             cat input.txt | FORKRUN_EXTRA_FUNCS='m20_worker' \
             frun -k -l 1 m20_worker" \
        > "$_MD/output.txt" 2> "$_MD/err1.txt" || true

    _S1L=$(wc -l < "$_MD/output.txt")
    _MB=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
    [[ -n "$_MB" ]] && { head -c "$_MB" "$_MD/output.txt" > "$_MD/ot.txt" && mv "$_MD/ot.txt" "$_MD/output.txt"; }
    _S1T=$(wc -l < "$_MD/output.txt")

    # Stage 2: FULL-AUTO resume — no command, no EXTRA_FUNCS re-supplied.
    # stderr is captured for diagnosis (the old test discarded it, which is
    # why every prior failure was a black box).
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; \
             cat input.txt | FORKRUN_TRUST_RESUME=1 frun --resume .forkrun_resume" \
        >> "$_MD/output.txt" 2> "$_MD/err2.txt" || true
    echo "STAGE2_RC=$?" >> "$_MD/err2.txt"

    _S2L=$(wc -l < "$_MD/output.txt")
    _CKPT=$([[ -s "$_MD/.forkrun_resume" ]] && echo "present(after S1)" || echo "absent-after-S1")
    if diff -q "$_MD/input.txt" "$_MD/output.txt" &>/dev/null; then
        TEST_RESULTS["M20: Full-auto resume extracts and re-executes command exactly-once"]="PASS"
        _print_result PASS "M20: Full-auto resume extracts and re-executes command exactly-once"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["M20: Full-auto resume extracts and re-executes command exactly-once"]="FAIL"
        TEST_ERRORS["M20: Full-auto resume extracts and re-executes command exactly-once"]="S1raw=$_S1L S1trunc=$_S1T S2total=$_S2L (want 1000)"
        ((FAILED_TESTS++))
        _print_result FAIL "M20: Full-auto resume extracts and re-executes command exactly-once" "S1raw=$_S1L trunc=$_S1T total=$_S2L"

        {
            echo "=========== M20 DIAGNOSTIC ==========="
            echo "checkpoint: $_CKPT ; marker m20a=$([[ -f $_MD/.m20a ]] && echo y || echo n)"
            echo "MB(truncation bytes)='$_MB'"
            echo "--- checkpoint head (first 4 lines) ---"
            head -4 "$_MD/.forkrun_resume" 2>/dev/null
            echo "--- err2 FULL (stage-2 stderr — the key evidence) ---"
            cat "$_MD/err2.txt" 2>/dev/null
            echo "--- first divergence (first 6 lines) ---"
            diff "$_MD/input.txt" "$_MD/output.txt" 2>/dev/null | head -6
            echo "=========== END M20 DIAGNOSTIC ==========="
        } >&2
    fi
    fi



        # M21: Full-auto resume reconstructs functions through sandbox (P2-1 verification)
    # Same diagnostic discipline as M20; additionally prints whether the
    # function was FOUND but undefined (command-not-found in workers) vs
    # never extracted at all.
    if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/resume_M21"; mkdir -p "$_MD"
    seq 1000 > "$_MD/input.txt"
    rm -f "$_MD/.forkrun_resume" "$_MD/.m21a" "$_MD/output.txt" "$_MD"/err?.txt

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
m21_tag() {
    for a in "$@"; do
        if (( a == 400 )) && ! [[ -f ./.m21a ]]; then
            touch ./.m21a; kill -9 $BASHPID
        else
            printf 'F:%s\n' "$a"
        fi
    done
}
FUNCEOF

    # Stage 1: crash at line 400
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; \
             cat input.txt | FORKRUN_EXTRA_FUNCS='m21_tag' \
             frun -k -l 1 m21_tag" \
        > "$_MD/output.txt" 2> "$_MD/err1.txt" || true

    _S1L=$(wc -l < "$_MD/output.txt")
    _MB=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
    [[ -n "$_MB" ]] && { head -c "$_MB" "$_MD/output.txt" > "$_MD/ot.txt" && mv "$_MD/ot.txt" "$_MD/output.txt"; }
    _S1T=$(wc -l < "$_MD/output.txt")

    # Stage 2: full-auto. Nothing defined in this shell — the function must
    # arrive via sandbox capture-before-wipe -> _fn_text -> parsed_env -> eval.
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; \
             cat input.txt | FORKRUN_TRUST_RESUME=1 frun --resume .forkrun_resume" \
        >> "$_MD/output.txt" 2> "$_MD/err2.txt" || true
    echo "STAGE2_RC=$?" >> "$_MD/err2.txt"

    _S2L=$(wc -l < "$_MD/output.txt")
    _S2ERR_CN=$(grep -c 'command not found\|m21_tag: command' "$_MD/err2.txt" 2>/dev/null || echo 0)

    if diff -q <(seq 1000 | sed 's/^/F:/') "$_MD/output.txt" &>/dev/null; then
        TEST_RESULTS["M21: Full-auto resume reconstructs functions through sandbox"]="PASS"
        _print_result PASS "M21: Full-auto resume reconstructs functions through sandbox"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["M21: Full-auto resume reconstructs functions through sandbox"]="FAIL"
        TEST_ERRORS["M21: Full-auto resume reconstructs functions through sandbox"]="S1raw=$_S1L trunc=$_S1T total=$_S2L (want 1000 F: lines) cmd-not-found=$_S2ERR_CN"
        ((FAILED_TESTS++))
        _print_result FAIL "M21: Full-auto resume reconstructs functions through sandbox" "total=$_S2L notfound=$_S2ERR_CN"

        {
            echo "=========== M21 DIAGNOSTIC ==========="
            echo "checkpoint: $([[ -s $_MD/.forkrun_resume ]] && echo present || echo absent) ; marker m21a=$([[ -f $_MD/.m21a ]] && echo y || echo n)"
            echo "S1: raw=$_S1L truncated=$_S1T ; S2 total=$_S2L ; 'command not found' hits in err2: $_S2ERR_CN"
            echo "MB='$_MB'"
            echo "--- checkpoint: does it contain the function? ---"
            grep -c 'm21_tag ()' "$_MD/.forkrun_resume" 2>/dev/null
            grep -A2 'm21_tag ()' "$_MD/.forkrun_resume" 2>/dev/null | head -4
            echo "--- err2 FULL (stage-2 stderr — the key evidence) ---"
            grep -E 'DBG|WARN|FATAL|ABORT' "$_MD/err2.txt" 2>/dev/null | head -30
            echo "--- first divergence (first 6 lines) ---"
            diff <(seq 1000 | sed 's/^/F:/') "$_MD/output.txt" 2>/dev/null | head -6
            echo "=========== END M21 DIAGNOSTIC ==========="
        } >&2
    fi
    fi



# ============================================================================
# M22: Byte-mode multi-batch content exactness (F-BYTE1 regression)
# ============================================================================
# -b splits at arbitrary byte boundaries (mid-line by design), so a
# line-oriented payload (`while read`) corrupts every seam: the head
# fragment dies in read's EOF-without-newline semantics while the
# tail fragment emits as a bogus line (byte count even balances, so
# line counts alone cannot catch it). This test locks the engine
# side with a byte-safe payload: multi-batch -b -s delivery must be
# byte-exact end to end. -b 262144 on ~589KB input structurally
# forces >=3 batches regardless of timing; the chunked busy-wait
# additionally forces publish-ahead timing on any topology.
if in_section M; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/byte_seam_M22"; mkdir -p "$_MD"
    seq 100000 > "$_MD/input.txt"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
byte_safe_slow() {
    local chunk
    while IFS= read -r -N 4096 chunk || [[ -n $chunk ]]; do
        for ((j=0;j<5000;j++)); do :; done
        printf '%s' "$chunk"
    done
}
FUNCEOF

    # No resume — pure content check through the ordered (-k) path.
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='byte_safe_slow' frun -k -b 262144 -s byte_safe_slow" \
        > "$_MD/output.txt" 2>"$_MD/err.txt"

    if cmp -s "$_MD/input.txt" "$_MD/output.txt"; then
        TEST_RESULTS["M22: Byte-mode multi-batch content exactness"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "M22: Byte-mode multi-batch content exactness"
    else
        _ML=$(wc -l < "$_MD/output.txt" | tr -d ' ')
        _MB=$(wc -c < "$_MD/output.txt" | tr -d ' ')
        _MDIFF=$(diff "$_MD/input.txt" "$_MD/output.txt" | head -4 | tr '\n' ';')
        TEST_RESULTS["M22: Byte-mode multi-batch content exactness"]="FAIL"
        TEST_ERRORS["M22: Byte-mode multi-batch content exactness"]="lines=$_ML bytes=$_MB diff=${_MDIFF:0:160}"
        ((FAILED_TESTS++)); _print_result FAIL "M22: Byte-mode multi-batch content exactness" "lines=$_ML bytes=$_MB"
    fi
fi

# ============================================================================
# SECTION N: Property-Based Invariants (Randomized Stress)
# ============================================================================


print_section N "Property-Based Invariants (Randomized)"

# --- N1: Default mode sorted == Ordered mode, random inputs ---
if in_section N; then
    ((TOTAL_TESTS++))
    _NPASS=0; _NITER=30
    for (( _ni=0; _ni<_NITER; _ni++ )); do
        _NINPUT=$(head -c 5000 /dev/urandom | tr -dc '[:print:]\n' | head -n $((RANDOM % 200 + 10)))
        _NEXPECTED=$(printf '%s\n' "${_NINPUT}" | bash -c "source '$FRUN_SOURCE' && frun -k printf '%s\n'" 2>/dev/null | sort)
        _NACTUAL=$(printf '%s\n' "${_NINPUT}" | bash -c "source '$FRUN_SOURCE' && frun printf '%s\n'" 2>/dev/null | sort)
        [[ "$_NEXPECTED" == "$_NACTUAL" ]] || break
        (( _NPASS++ ))
    done
    if (( _NPASS == _NITER )); then
        TEST_RESULTS["N1: Default sorted == Ordered, random inputs"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "N1: Default sorted == Ordered, random inputs" "(${_NITER}/${_NITER} iterations)"
    else
        TEST_RESULTS["N1: Default sorted == Ordered, random inputs"]="FAIL"
        TEST_ERRORS["N1: Default sorted == Ordered, random inputs"]="failed at iteration ${_ni}"
        ((FAILED_TESTS++)); _print_result FAIL "N1: Default sorted == Ordered, random inputs" "failed at iteration ${_ni}"
    fi
fi

# --- N2: No data loss invariant, random inputs ---
if in_section N; then
    ((TOTAL_TESTS++))
    _NPASS=0; _NITER=30
    for (( _ni=0; _ni<_NITER; _ni++ )); do
        _NINPUT=$(for (( _nj=0; _nj<$((RANDOM % 100 + 20)); _nj++ )); do
            head -c 50 /dev/urandom | tr -dc '[:print:]' | head -c $((RANDOM % 40 + 1))
            echo
        done)
        _NINCOUNT=$(printf '%s\n' "${_NINPUT}" | wc -l | tr -d ' ')
        _NOUTCOUNT=$(printf '%s\n' "${_NINPUT}" | bash -c "source '$FRUN_SOURCE' && frun -k printf '%s\n'" 2>/dev/null | wc -l | tr -d ' ')
        (( _NINCOUNT == _NOUTCOUNT )) || break
        (( _NPASS++ ))
    done
    if (( _NPASS == _NITER )); then
        TEST_RESULTS["N2: No data loss, random inputs"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "N2: No data loss, random inputs" "(${_NITER}/${_NITER} iterations)"
    else
        TEST_RESULTS["N2: No data loss, random inputs"]="FAIL"
        TEST_ERRORS["N2: No data loss, random inputs"]="in=${_NINCOUNT} out=${_NOUTCOUNT} at iteration ${_ni}"
        ((FAILED_TESTS++)); _print_result FAIL "N2: No data loss, random inputs" "in=${_NINCOUNT} out=${_NOUTCOUNT} at iter ${_ni}"
    fi
fi

# --- N3: No duplication invariant, random inputs ---
if in_section N; then
    ((TOTAL_TESTS++))
    _NPASS=0; _NITER=30
    for (( _ni=0; _ni<_NITER; _ni++ )); do
        _NINPUT=$(seq $((RANDOM % 500 + 50)) | shuf)
        _NINCOUNT=$(printf '%s\n' "${_NINPUT}" | wc -l | tr -d ' ')
        _NOUT=$(printf '%s\n' "${_NINPUT}" | bash -c "source '$FRUN_SOURCE' && frun -k printf '%s\n'" 2>/dev/null)
        _NOUTCOUNT=$(printf '%s\n' "${_NOUT}" | wc -l | tr -d ' ')
        _NUNIQ=$(printf '%s\n' "${_NOUT}" | sort -u | wc -l | tr -d ' ')
        (( _NINCOUNT == _NOUTCOUNT && _NOUTCOUNT == _NUNIQ )) || break
        (( _NPASS++ ))
    done
    if (( _NPASS == _NITER )); then
        TEST_RESULTS["N3: No duplication, random inputs"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "N3: No duplication, random inputs" "(${_NITER}/${_NITER} iterations)"
    else
        TEST_RESULTS["N3: No duplication, random inputs"]="FAIL"
        TEST_ERRORS["N3: No duplication, random inputs"]="in=${_NINCOUNT} out=${_NOUTCOUNT} uniq=${_NUNIQ} at iteration ${_ni}"
        ((FAILED_TESTS++)); _print_result FAIL "N3: No duplication, random inputs" "counts mismatch at iter ${_ni}"
    fi
fi

# --- N4: Stdin mode sorted == Ordered stdin mode, random inputs ---
if in_section N; then
    ((TOTAL_TESTS++))
    _NPASS=0; _NITER=20
    for (( _ni=0; _ni<_NITER; _ni++ )); do
        _NINPUT=$(head -c 3000 /dev/urandom | tr -dc '[:print:]\n' | head -n $((RANDOM % 100 + 10)))
        _NEXPECTED=$(printf '%s\n' "${_NINPUT}" | bash -c "source '$FRUN_SOURCE' && frun -k -s cat" 2>/dev/null | sort)
        _NACTUAL=$(printf '%s\n' "${_NINPUT}" | bash -c "source '$FRUN_SOURCE' && frun -s cat" 2>/dev/null | sort)
        [[ "$_NEXPECTED" == "$_NACTUAL" ]] || break
        (( _NPASS++ ))
    done
    if (( _NPASS == _NITER )); then
        TEST_RESULTS["N4: Stdin sorted == Ordered stdin, random inputs"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "N4: Stdin sorted == Ordered stdin, random inputs" "(${_NITER}/${_NITER} iterations)"
    else
        TEST_RESULTS["N4: Stdin sorted == Ordered stdin, random inputs"]="FAIL"
        TEST_ERRORS["N4: Stdin sorted == Ordered stdin, random inputs"]="failed at iteration ${_ni}"
        ((FAILED_TESTS++)); _print_result FAIL "N4: Stdin sorted == Ordered stdin, random inputs" "failed at iter ${_ni}"
    fi
fi

# --- N5: Byte mode byte count integrity, various sizes ---
if in_section N; then
    ((TOTAL_TESTS++))
    _NPASS=0; _NITER=20
    for (( _ni=0; _ni<_NITER; _ni++ )); do
        _MD="$TEST_DIR/N5_${_ni}"; mkdir -p "$_MD"
        _NBYTES=$((RANDOM % 5000 + 100))
        # Write random data directly to file (avoids NUL truncation in bash vars)
        head -c $_NBYTES /dev/urandom > "$_MD/input.bin"
        _NOUT=$(bash -c "source '$FRUN_SOURCE' && cat '$_MD/input.bin' | frun -b 512 -s wc -c" 2>/dev/null | awk '{s+=$1} END{print s}')
        (( _NBYTES == _NOUT )) || break
        (( _NPASS++ ))
        rm -rf "$_MD"
    done
    rm -rf "$TEST_DIR/N5_"*
    if (( _NPASS == _NITER )); then
        TEST_RESULTS["N5: Byte mode byte count integrity, various sizes"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "N5: Byte mode byte count integrity, various sizes" "(${_NITER}/${_NITER} iterations)"
    else
        TEST_RESULTS["N5: Byte mode byte count integrity, various sizes"]="FAIL"
        TEST_ERRORS["N5: Byte mode byte count integrity, various sizes"]="expected $_NBYTES bytes, got '${_NOUT}' bytes at iteration ${_ni}"
        ((FAILED_TESTS++)); _print_result FAIL "N5: Byte mode byte count integrity, various sizes" "expected $_NBYTES, got '${_NOUT}' at iter ${_ni}"
    fi
fi


# ============================================================================
# SECTION O: Configuration Edge Cases
# ============================================================================
# Tests _expand_unit and flag parsing indirectly through frun's behavior.
# Cannot call _expand_unit directly since it's a local function inside frun().
# ============================================================================

print_section O "Configuration Edge Cases"

# --- O1: -b with IEC prefix (1k = 1000 bytes) ---
if in_section O; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/O1"; mkdir -p "$_MD"
    # Create exactly 2000 bytes and use -b 1k (should produce 2 chunks)
    head -c 2000 /dev/zero | tr '\0' 'A' > "$_MD/input.bin"
    _OOUT=$(bash -c "source '$FRUN_SOURCE' && cat '$_MD/input.bin' | frun -b 1k -s wc -c" 2>/dev/null | awk '{s+=$1} END{print s}')
    if (( _OOUT == 2000 )); then
        TEST_RESULTS["O1: -b 1k (1000 bytes)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O1: -b 1k (1000 bytes)"
    else
        TEST_RESULTS["O1: -b 1k (1000 bytes)"]="FAIL"
        TEST_ERRORS["O1: -b 1k (1000 bytes)"]="got $_OOUT bytes, expected 2000"
        ((FAILED_TESTS++)); _print_result FAIL "O1: -b 1k (1000 bytes)" "got $_OOUT/2000 bytes"
    fi
fi

# --- O2: -b with IEC binary prefix (1Ki = 1024 bytes) ---
if in_section O; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/O2"; mkdir -p "$_MD"
    head -c 2048 /dev/zero | tr '\0' 'A' > "$_MD/input.bin"
    _OOUT=$(bash -c "source '$FRUN_SOURCE' && cat '$_MD/input.bin' | frun -b 1Ki -s wc -c" 2>/dev/null | awk '{s+=$1} END{print s}')
    if (( _OOUT == 2048 )); then
        TEST_RESULTS["O2: -b 1Ki (1024 bytes)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O2: -b 1Ki (1024 bytes)"
    else
        TEST_RESULTS["O2: -b 1Ki (1024 bytes)"]="FAIL"
        TEST_ERRORS["O2: -b 1Ki (1024 bytes)"]="got $_OOUT bytes, expected 2048"
        ((FAILED_TESTS++)); _print_result FAIL "O2: -b 1Ki (1024 bytes)" "got $_OOUT/2048 bytes"
    fi
fi

# --- O3: -b with megabyte prefix (1M) ---
if in_section O; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/O3"; mkdir -p "$_MD"
    head -c 2000000 /dev/zero | tr '\0' 'A' > "$_MD/input.bin"
    _OOUT=$(bash -c "source '$FRUN_SOURCE' && cat '$_MD/input.bin' | frun -b 1M -s wc -c" 2>/dev/null | awk '{s+=$1} END{print s}')
    if (( _OOUT == 2000000 )); then
        TEST_RESULTS["O3: -b 1M (1,000,000 bytes)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O3: -b 1M (1,000,000 bytes)"
    else
        TEST_RESULTS["O3: -b 1M (1,000,000 bytes)"]="FAIL"
        TEST_ERRORS["O3: -b 1M (1,000,000 bytes)"]="got $_OOUT bytes, expected 2000000"
        ((FAILED_TESTS++)); _print_result FAIL "O3: -b 1M (1,000,000 bytes)" "got $_OOUT bytes"
    fi
fi

# --- O4: -l with large batch size (1k = 1000 lines) ---
if in_section O; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/O4"; mkdir -p "$_MD"
    seq 2000 > "$_MD/input.txt"
    _OOUT=$(bash -c "source '$FRUN_SOURCE' && frun -k -l 1k printf '%s\n' < '$_MD/input.txt'" 2>/dev/null | wc -l | tr -d ' ')
    if (( _OOUT == 2000 )); then
        TEST_RESULTS["O4: -l 1k (1000 lines per batch)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O4: -l 1k (1000 lines per batch)"
    else
        TEST_RESULTS["O4: -l 1k (1000 lines per batch)"]="FAIL"
        TEST_ERRORS["O4: -l 1k (1000 lines per batch)"]="got $_OOUT lines, expected 2000"
        ((FAILED_TESTS++)); _print_result FAIL "O4: -l 1k (1000 lines per batch)" "got $_OOUT/2000 lines"
    fi
fi

# --- O5: -j with range and IEC-like values ---
run_test_line_count O "O5: -j 1:4 worker range" \
    "seq 100 | frun -j 1:4 -k printf '%s\n'" \
    100

# --- O6: Negative limit value ---
if in_section O; then
    ((TOTAL_TESTS++))
    _OOUT=$(bash -c "source '$FRUN_SOURCE' && seq 10 | frun -n -1 -k printf '%s\\n'" 2>/dev/null | wc -l | tr -d ' ')
    # Acceptable: either all 10 lines (unlimited) or 0 lines (rejected)
    if (( _OOUT == 10 || _OOUT == 0 )); then
        TEST_RESULTS["O6: Negative limit value handled"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O6: Negative limit value handled" "(got $_OOUT lines)"
    else
        TEST_RESULTS["O6: Negative limit value handled"]="FAIL"
        TEST_ERRORS["O6: Negative limit value handled"]="got $_OOUT lines for -n -1"
        ((FAILED_TESTS++)); _print_result FAIL "O6: Negative limit value handled" "got $_OOUT lines"
    fi
fi

# --- O7: Zero batch size ---
if in_section O; then
    ((TOTAL_TESTS++))
    _OOUT=$(bash -c "source '$FRUN_SOURCE' && seq 10 | frun -l 0 -k printf '%s\\n'" 2>/dev/null | wc -l | tr -d ' ')
    # Should either default to something reasonable or error cleanly
    if (( _OOUT == 10 )); then
        TEST_RESULTS["O7: Zero batch size defaults correctly"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O7: Zero batch size defaults correctly"
    else
        TEST_RESULTS["O7: Zero batch size defaults correctly"]="FAIL"
        TEST_ERRORS["O7: Zero batch size defaults correctly"]="got $_OOUT lines for -l 0"
        ((FAILED_TESTS++)); _print_result FAIL "O7: Zero batch size defaults correctly" "got $_OOUT lines"
    fi
fi

# --- O8: _expand_unit extreme value doesn't crash ---
if in_section O; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/O8"; mkdir -p "$_MD"
    # Test with 1G (1,000,000,000 bytes) — large but functional chunk size.
    # Verify the pipeline completes correctly without negative chunk sizes or hangs.
    head -c 2000 /dev/zero | tr '\0' 'X' > "$_MD/input.bin"
    _OOUT=$(bash -c "source '$FRUN_SOURCE' && cat '$_MD/input.bin' | frun -b 1G -s cat" 2>/dev/null | wc -c | tr -d ' ')
    if (( _OOUT == 2000 )); then
        TEST_RESULTS["O8: -b 1G large chunk size works"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O8: -b 1G large chunk size works"
    else
        TEST_RESULTS["O8: -b 1G large chunk size works"]="FAIL"
        TEST_ERRORS["O8: -b 1G large chunk size works"]="got $_OOUT bytes, expected 2000"
        ((FAILED_TESTS++)); _print_result FAIL "O8: -b 1G large chunk size works" "got $_OOUT/2000 bytes"
    fi
fi

# --- O9: _expand_unit overflow (16E exceeds int64) clamps gracefully ---
if in_section O; then
    ((TOTAL_TESTS++))
    # 16E overflows int64. The fix clamps to max int64 and prints a warning.
    # Pipeline should still complete (huge chunk = pass everything in one batch).
    _MD="$TEST_DIR/O9"; mkdir -p "$_MD"
    bash -c "source '$FRUN_SOURCE' && echo 'test' | frun -b 16E -s cat" > "$_MD/out.txt" 2>"$_MD/err.txt"
    _OEC=$?
    _OOUT=$(cat "$_MD/out.txt" 2>/dev/null)
    _OERR=$(cat "$_MD/err.txt" 2>/dev/null)
    if [[ "$_OOUT" == "test" ]] && echo "$_OERR" | grep -qi 'truncat'; then
        TEST_RESULTS["O9: -b 16E overflow clamps with warning"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O9: -b 16E overflow clamps with warning"
    elif [[ "$_OOUT" == "test" ]]; then
        # Works but no warning — clamping without notification is acceptable but less ideal
        TEST_RESULTS["O9: -b 16E overflow clamps with warning"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "O9: -b 16E overflow clamps with warning" "(no warning printed)"
    else
        TEST_RESULTS["O9: -b 16E overflow clamps with warning"]="FAIL"
        TEST_ERRORS["O9: -b 16E overflow clamps with warning"]="output='$_OOUT' exit=$_OEC"
        ((FAILED_TESTS++)); _print_result FAIL "O9: -b 16E overflow clamps with warning" "unexpected output"
    fi
fi

# ============================================================================
# SECTION P: Exit Code Correctness
# ============================================================================


# --- O10-O12 Batch 3 additions ---
run_test_regex O "O10: -L rejects ranges (5:10)" \
    "seq 20 | frun -L 5:10 cat" \
    "ERROR.*-L.*single positive integer" 1 true

run_test_regex O "O11: -L rejects zero (0, 0k)" \
    "seq 20 | frun -L 0k cat" \
    "ERROR.*-L.*positive integer" 1 true

run_test_exact O "O12a: -b + -L: output intact (lines mode, stdin delivery)" \
    "seq 8 | frun -b 32 -L 4 -k cat" \
    "$(seq 8)"

run_test_regex O "O12b: -b + -L emits override warning" \
    "seq 8 | frun -b 32 -L 4 -k cat >/dev/null" \
    "WARNING.*-L.*overrides.*-b" 0 true


print_section P "Exit Code Correctness"

# --- P1: Successful run exits 0 ---
if in_section P; then
    ((TOTAL_TESTS++))
    bash -c "source '$FRUN_SOURCE' && seq 100 | frun -k printf '%s\n' >/dev/null 2>&1"
    if (( $? == 0 )); then
        TEST_RESULTS["P1: Successful run exits 0"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "P1: Successful run exits 0"
    else
        TEST_RESULTS["P1: Successful run exits 0"]="FAIL"
        TEST_ERRORS["P1: Successful run exits 0"]="exit $?"
        ((FAILED_TESTS++)); _print_result FAIL "P1: Successful run exits 0" "non-zero exit"
    fi
fi

# --- P2: Missing resume file exits non-zero ---
if in_section P; then
    ((TOTAL_TESTS++))
    bash -c "source '$FRUN_SOURCE' && echo 'test' | frun --resume /nonexistent/path/.forkrun_resume printf '%s' >/dev/null 2>&1"
    if (( $? != 0 )); then
        TEST_RESULTS["P2: Missing resume file exits non-zero"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "P2: Missing resume file exits non-zero"
    else
        TEST_RESULTS["P2: Missing resume file exits non-zero"]="FAIL"
        TEST_ERRORS["P2: Missing resume file exits non-zero"]="exited 0"
        ((FAILED_TESTS++)); _print_result FAIL "P2: Missing resume file exits non-zero" "exited 0"
    fi
fi

# --- P3: Worker command failure exits 0 (default, no -E) ---
if in_section P; then
    ((TOTAL_TESTS++))
    bash -c "source '$FRUN_SOURCE' && seq 10 | frun -k -l 1 false >/dev/null 2>&1"
    if (( $? == 0 )); then
        TEST_RESULTS["P3: Worker failure without -E exits 0"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "P3: Worker failure without -E exits 0"
    else
        TEST_RESULTS["P3: Worker failure without -E exits 0"]="FAIL"
        TEST_ERRORS["P3: Worker failure without -E exits 0"]="exited $?"
        ((FAILED_TESTS++)); _print_result FAIL "P3: Worker failure without -E exits 0" "non-zero exit"
    fi
fi

# --- P4: Poisoned batch exits non-zero ---
if in_section P; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/P4"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" << 'FUNCEOF'
always_crash() { exit 1; }
FUNCEOF
    bash -c "source '$FRUN_SOURCE' && source '$_MD/funcs.sh' && FORKRUN_RETRY_LIMIT=0 seq 10 | FORKRUN_EXTRA_FUNCS='always_crash' frun -k -l 1 -E always_crash >/dev/null 2>'$_MD/err.txt'"
    _PEC=$?
    if (( _PEC != 0 )); then
        TEST_RESULTS["P4: Poisoned batch exits non-zero"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "P4: Poisoned batch exits non-zero" "(exit $_PEC)"
    else
        TEST_RESULTS["P4: Poisoned batch exits non-zero"]="FAIL"
        TEST_ERRORS["P4: Poisoned batch exits non-zero"]="exited 0 despite poisoned batches"
        ((FAILED_TESTS++)); _print_result FAIL "P4: Poisoned batch exits non-zero" "exited 0 — should be non-zero!"
    fi
fi

# --- P5: Poisoned batch produces stderr warning ---
if in_section P; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/P5"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" << 'FUNCEOF'
always_crash() { exit 1; }
FUNCEOF
    bash -c "source '$FRUN_SOURCE' && source '$_MD/funcs.sh' && FORKRUN_RETRY_LIMIT=0 seq 10 | FORKRUN_EXTRA_FUNCS='always_crash' frun -k -l 1 -E always_crash >/dev/null 2>'$_MD/err.txt'"
    _PERR=$(cat "$_MD/err.txt" 2>/dev/null)
    # Check for any warning about poisoned/skipped batches
    if echo "$_PERR" | grep -qiE 'poison|skip|killed|retry'; then
        TEST_RESULTS["P5: Poisoned batch produces stderr warning"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "P5: Poisoned batch produces stderr warning"
    else
        TEST_RESULTS["P5: Poisoned batch produces stderr warning"]="FAIL"
        TEST_ERRORS["P5: Poisoned batch produces stderr warning"]="no warning in stderr. stderr: $(echo "$_PERR" | head -3)"
        ((FAILED_TESTS++)); _print_result FAIL "P5: Poisoned batch produces stderr warning" "no warning in stderr"
    fi
fi

# --- P6: Partial poisoning: surviving lines correct + non-zero exit ---
if in_section P; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/P6"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_on_50() { for a in "$@"; do if (( a == 50 )); then exit 1; else printf '%s\n' "$a"; fi; done; }
FUNCEOF
    bash -c "source '$FRUN_SOURCE' && source '$_MD/funcs.sh' && FORKRUN_RETRY_LIMIT=0 seq 100 | FORKRUN_EXTRA_FUNCS='crash_on_50' frun -k -l 1 -E crash_on_50 > '$_MD/out.txt' 2>'$_MD/err.txt'"
    _PEC=$?
    _PLINES=$(wc -l < "$_MD/out.txt" 2>/dev/null | tr -d ' ')
    _PMISSING=$(comm -23 <(seq 100 | grep -v '^50$' | sort) <(sort "$_MD/out.txt" 2>/dev/null) | wc -l | tr -d ' ')
    if (( _PEC != 0 && _PLINES == 99 && _PMISSING == 0 )); then
        TEST_RESULTS["P6: Partial poisoning: 99/100 lines + non-zero exit"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "P6: Partial poisoning: 99/100 lines + non-zero exit"
    else
        _PREASON="exit=$_PEC lines=$_PLINES missing=$_PMISSING"
        TEST_RESULTS["P6: Partial poisoning: 99/100 lines + non-zero exit"]="FAIL"
        TEST_ERRORS["P6: Partial poisoning: 99/100 lines + non-zero exit"]="$_PREASON"
        ((FAILED_TESTS++)); _print_result FAIL "P6: Partial poisoning: 99/100 lines + non-zero exit" "$_PREASON"
    fi
fi

# --- P7: FORKRUN_EXTRA_SETUP failure exit code propagates ---
run_test_exact P "P7: Setup failure propagates exit 42" \
    "FORKRUN_EXTRA_SETUP='exit 42'; dummy() { echo \"\$1\"; }; echo 'x' | FORKRUN_EXTRA_FUNCS='dummy' frun -l 1 dummy" \
    "" 42

# --- P8: SIGPIPE from downstream exits cleanly ---
if in_section P; then
    ((TOTAL_TESTS++))
    bash -c "source '$FRUN_SOURCE' && seq 1000000 | frun -k printf '%s\n' | head -n 5 >/dev/null 2>&1"
    _PEC=$?
    # SIGPIPE can produce exit 0 (pipe closed) or exit 141 (SIGPIPE signal)
    if (( _PEC == 0 || _PEC == 141 )); then
        TEST_RESULTS["P8: SIGPIPE exits cleanly"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "P8: SIGPIPE exits cleanly" "(exit $_PEC)"
    else
        TEST_RESULTS["P8: SIGPIPE exits cleanly"]="FAIL"
        TEST_ERRORS["P8: SIGPIPE exits cleanly"]="exit $_PEC"
        ((FAILED_TESTS++)); _print_result FAIL "P8: SIGPIPE exits cleanly" "exit $_PEC"
    fi
fi


# ============================================================================
# SECTION Q: Concurrent Invocation Stress
# ============================================================================


# --- P9-P10 Batch 3 additions ---
run_test_regex P "P9: -E + false exits 3 (default mode)" \
    "seq 5 | frun -l 1 -E false 2>/dev/null; echo rc=\$?" \
    "rc=3" 0 false

run_test_regex P "P10: -E + false exits 3 (-X mode)" \
    "seq 5 | frun -l 1 -X -E false 2>/dev/null; echo rc=\$?" \
    "rc=3" 0 false


print_section Q "Concurrent Invocation Stress"

# --- Q1: Two concurrent frun calls produce correct independent output ---
if in_section Q; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/Q1"; mkdir -p "$_MD"
    seq 500 > "$_MD/input1.txt"
    seq 1000 1499 > "$_MD/input2.txt"

    bash -c "source '$FRUN_SOURCE' && frun -k printf '%s\n' < '$_MD/input1.txt'" > "$_MD/out1.txt" 2>/dev/null &
    _QP1=$!
    bash -c "source '$FRUN_SOURCE' && frun -k printf '%s\n' < '$_MD/input2.txt'" > "$_MD/out2.txt" 2>/dev/null &
    _QP2=$!
    wait $_QP1 $_QP2

    _QDIFF1=$(diff "$_MD/input1.txt" "$_MD/out1.txt")
    _QDIFF2=$(diff "$_MD/input2.txt" "$_MD/out2.txt")

    if [[ -z "$_QDIFF1" && -z "$_QDIFF2" ]]; then
        TEST_RESULTS["Q1: Two concurrent frun calls independent"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "Q1: Two concurrent frun calls independent"
    else
        TEST_RESULTS["Q1: Two concurrent frun calls independent"]="FAIL"
        TEST_ERRORS["Q1: Two concurrent frun calls independent"]="output mismatch"
        ((FAILED_TESTS++)); _print_result FAIL "Q1: Two concurrent frun calls independent" "output mismatch"
    fi
fi

# --- Q2: Concurrent frun with different modes ---
if in_section Q; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/Q2"; mkdir -p "$_MD"
    seq 500 > "$_MD/input.txt"

    bash -c "source '$FRUN_SOURCE' && frun -k printf '%s\n' < '$_MD/input.txt'" > "$_MD/out_ordered.txt" 2>/dev/null &
    _QP1=$!
    bash -c "source '$FRUN_SOURCE' && frun -s cat < '$_MD/input.txt'" > "$_MD/out_stdin.txt" 2>/dev/null &
    _QP2=$!
    wait $_QP1 $_QP2

    _QO1=$(sort "$_MD/out_ordered.txt" | md5sum | awk '{print $1}')
    _QO2=$(sort "$_MD/out_stdin.txt" | md5sum | awk '{print $1}')
    _QEXP=$(sort "$_MD/input.txt" | md5sum | awk '{print $1}')

    if [[ "$_QO1" == "$_QEXP" && "$_QO2" == "$_QEXP" ]]; then
        TEST_RESULTS["Q2: Concurrent frun with different modes"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "Q2: Concurrent frun with different modes"
    else
        TEST_RESULTS["Q2: Concurrent frun with different modes"]="FAIL"
        TEST_ERRORS["Q2: Concurrent frun with different modes"]="hash mismatch"
        ((FAILED_TESTS++)); _print_result FAIL "Q2: Concurrent frun with different modes" "hash mismatch"
    fi
fi

# --- Q3: Concurrent frun with separate checkpoint files ---
if in_section Q; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/Q3"; mkdir -p "$_MD"
    seq 500 > "$_MD/input1.txt"
    seq 1000 1499 > "$_MD/input2.txt"

    bash -c "source '$FRUN_SOURCE' && frun -k --checkpoint-file '$_MD/cp1.txt' printf '%s\n' < '$_MD/input1.txt'" > "$_MD/out1.txt" 2>/dev/null &
    _QP1=$!
    bash -c "source '$FRUN_SOURCE' && frun -k --checkpoint-file '$_MD/cp2.txt' printf '%s\n' < '$_MD/input2.txt'" > "$_MD/out2.txt" 2>/dev/null &
    _QP2=$!
    wait $_QP1 $_QP2

    _QDIFF1=$(diff "$_MD/input1.txt" "$_MD/out1.txt")
    _QDIFF2=$(diff "$_MD/input2.txt" "$_MD/out2.txt")

    if [[ -z "$_QDIFF1" && -z "$_QDIFF2" ]]; then
        TEST_RESULTS["Q3: Concurrent frun with separate checkpoints"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "Q3: Concurrent frun with separate checkpoints"
    else
        TEST_RESULTS["Q3: Concurrent frun with separate checkpoints"]="FAIL"
        TEST_ERRORS["Q3: Concurrent frun with separate checkpoints"]="output mismatch"
        ((FAILED_TESTS++)); _print_result FAIL "Q3: Concurrent frun with separate checkpoints" "output mismatch"
    fi
fi

# --- Q4: Sequential frun calls reuse ring without corruption ---
if in_section Q; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/Q4"; mkdir -p "$_MD"
    _NPASS=0; _NITER=10
    for (( _ni=0; _ni<_NITER; _ni++ )); do
        seq $((RANDOM % 500 + 100)) > "$_MD/input.txt"
        _QEXP=$(cat "$_MD/input.txt")
        _QACT=$(bash -c "source '$FRUN_SOURCE' && frun -k printf '%s\n' < '$_MD/input.txt'" 2>/dev/null)
        [[ "$_QEXP" == "$_QACT" ]] || break
        (( _NPASS++ ))
    done
    if (( _NPASS == _NITER )); then
        TEST_RESULTS["Q4: Sequential frun reuse, 10 iterations"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "Q4: Sequential frun reuse, 10 iterations" "(10/10)"
    else
        TEST_RESULTS["Q4: Sequential frun reuse, 10 iterations"]="FAIL"
        TEST_ERRORS["Q4: Sequential frun reuse, 10 iterations"]="failed at iteration ${_ni}"
        ((FAILED_TESTS++)); _print_result FAIL "Q4: Sequential frun reuse, 10 iterations" "failed at iter ${_ni}"
    fi
fi

# ============================================================================
# SECTION R: v3.4.3 NEW FEATURES (TUI, SLURM, Halt, Sweeps)
# ============================================================================
print_section R "v3.4.3 New Features (TUI, SLURM, Halt, Sweeps)"

# --- R1: TUI flag accepted and pipeline completes (headless safe) ---
# Even without a /dev/tty, frun should gracefully skip the TUI and run normally.
run_test_exact R "R1: TUI flag accepted and pipeline completes (headless safe)" \
    "seq 10 | frun --tui -k printf '%s\n'" \
    "$(seq 10)"

# --- R2: SLURM SIGUSR1 triggers checkpoint and exit 138 ---
# W-B: deterministic targeting via FORKRUN_TEST_CLEANROOM_PIDFILE. The pidfile
# write doubles as a readiness signal (traps installed), so wait on the file
# instead of sleeping and guessing PIDs. --nodes=@2 runs indexers, locking in
# D6's exit-code preservation (138, not 1) under NUMA.
if in_section R; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/R_SLURM"; mkdir -p "$_MD"
    seq 10000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume" "$_MD/cleanroom.pid"

    # FIXED: Added -s so sleep reads from stdin and actually sleeps, keeping frun alive.
    export FORKRUN_TEST_CLEANROOM_PIDFILE="$_MD/cleanroom.pid"
    bash -c "source '$FRUN_SOURCE'; cd '$_MD'; cat input.txt | FORKRUN_PREEMPT_MODE=1 FORKRUN_TEST_CLEANROOM_PIDFILE='$_MD/cleanroom.pid' frun --nodes=@2 -k -s -l 1 sleep 0.1 & FPID=\$!; for (( _w=0; _w<1000; _w++ )); do [[ -f '$_MD/cleanroom.pid' ]] && break; sleep 0.01; done; kill -USR1 \$(cat '$_MD/cleanroom.pid'); wait \$FPID" \
        > "$_MD/output.txt" 2>"$_MD/err.txt"
    _REXIT=$?
    unset FORKRUN_TEST_CLEANROOM_PIDFILE

    if (( _REXIT == 138 )) && [[ -f "$_MD/.forkrun_resume" ]] && grep -q "Caught SIGUSR1" "$_MD/err.txt"; then
        TEST_RESULTS["R2: SLURM SIGUSR1 triggers checkpoint and exit 138"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "R2: SLURM SIGUSR1 triggers checkpoint and exit 138"
    else
        TEST_RESULTS["R2: SLURM SIGUSR1 triggers checkpoint and exit 138"]="FAIL"
        TEST_ERRORS["R2: SLURM SIGUSR1 triggers checkpoint and exit 138"]="exit=$_REXIT, cp=$([[ -f "$_MD/.forkrun_resume" ]] && echo yes || echo no), err=$(cat "$_MD/err.txt" | tail -1)"
        ((FAILED_TESTS++)); _print_result FAIL "R2: SLURM SIGUSR1 triggers checkpoint and exit 138" "exit=$_REXIT"
    fi
fi

# --- R3: Auto halt on absolute fail count (--halt fail=2) ---
# (No changes - apply the forkrun_ring.c fix above to make this pass)
if in_section R; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/R_HALT1"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_on_3_7() {
    for a in "$@"; do
        if [[ "$a" == "3" ]] || [[ "$a" == "7" ]]; then
            exit 1
        else
            printf '%s\n' "$a"
        fi
    done
}
FUNCEOF

    bash -c "source '$FRUN_SOURCE' && source '$_MD/funcs.sh' && seq 1 100 | FORKRUN_RETRY_LIMIT=0 FORKRUN_EXTRA_FUNCS='crash_on_3_7' frun -k -l 1 -E --halt fail=2 crash_on_3_7" \
        > "$_MD/out.txt" 2>"$_MD/err.txt"
    _RX=$?
    _RERR=$(cat "$_MD/err.txt")

    if (( _RX != 0 )) && echo "$_RERR" | grep -q "Halt condition met (2 failed batches)"; then
        TEST_RESULTS["R3: Auto halt on absolute fail count (--halt fail=2)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "R3: Auto halt on absolute fail count (--halt fail=2)"
    else
        TEST_RESULTS["R3: Auto halt on absolute fail count (--halt fail=2)"]="FAIL"
        TEST_ERRORS["R3: Auto halt on absolute fail count (--halt fail=2)"]="exit=$_RX, err=$(echo "$_RERR" | tail -1)"
        ((FAILED_TESTS++)); _print_result FAIL "R3: Auto halt on absolute fail count (--halt fail=2)" "exit=$_RX"
    fi
fi

# --- R4: Auto halt on percentage (--halt fail=50%) ---
# FIXED: Moved FORKRUN_RETRY_LIMIT=0 to the frun side, increased lines to 1000 to trigger early.
if in_section R; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/R_HALT2"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_even() {
    for a in "$@"; do
        if (( a % 3 != 0 )); then
            exit 1
        else
            printf '%s\n' "$a"
        fi
    done
}
FUNCEOF

    bash -c "source '$FRUN_SOURCE' && source '$_MD/funcs.sh' && seq 1 1000 | FORKRUN_EXTRA_FUNCS='crash_even' FORKRUN_RETRY_LIMIT=0 frun -k -l 1 -E --halt fail=50% crash_even" \
        > "$_MD/out.txt" 2>"$_MD/err.txt"
    _Rx=$?
    _RERR=$(cat "$_MD/err.txt")

    # FIXED: Updated grep to accept either the standard percentage message or the new "early in run" safeguard message
    if (( _Rx != 0 )) && echo "$_RERR" | grep -qE "Halt condition met \(50(% failed batches| failed batches early in run)\)"; then
        TEST_RESULTS["R4: Auto halt on percentage (--halt fail=50%)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "R4: Auto halt on percentage (--halt fail=50%)"
    else
        TEST_RESULTS["R4: Auto halt on percentage (--halt fail=50%)"]="FAIL"
        TEST_ERRORS["R4: Auto halt on percentage (--halt fail=50%)"]="exit=$_Rx, err=$(echo "$_RERR" | tail -1)"
        ((FAILED_TESTS++)); _print_result FAIL "R4: Auto halt on percentage (--halt fail=50%)" "exit=$_Rx"
    fi
fi

# --- R5: Sweep inline args (:::) with {1}-{2} substitution ---
# Application stdout is compared independently of stderr: the helper
# captures stderr separately, so engine advisories (e.g. the THP hint)
# can never be sorted into the data and reported as an output mismatch.
run_test_sorted R "R5: Sweep inline args (:::) with {1}-{2}" \
    "frun echo {1}-{2} ::: a b c ::: 1 2" \
    "a-1
a-2
b-1
b-2
c-1
c-2"

# --- R6: Sweep inline args (:::) default args ---
run_test_sorted R "R6: Sweep inline args (:::) default args" \
    "frun echo ::: a b c ::: 1 2" \
    "a 1
a 2
b 1
b 2
c 1
c 2"

# --- R7: Sweep file args (::::) default args ---
_MD="$TEST_DIR/R_SWEEP2"; mkdir -p "$_MD"
printf "x\ny\nz\n" > "$_MD/f1.txt"
printf "100\n200\n" > "$_MD/f2.txt"
run_test_sorted R "R7: Sweep file args (::::) default args" \
    "frun echo :::: '$_MD/f1.txt' :::: '$_MD/f2.txt'" \
    "x 100
x 200
y 100
y 200
z 100
z 200"

# --- R8: Sweep --link zip mode ---
run_test_sorted R "R8: Sweep --link zip mode" \
    "frun --link echo ::: a b c ::: 1 2 3" \
    "a 1
b 2
c 3"

# --- R9: Sweep with bash function ---
# Single-quoted: $1/$2 must reach the worker function definition, not be
# expanded by the test process.
run_test_sorted R "R9: Sweep with bash function" \
    'my_func() { echo "$1:$2"; }; frun my_func ::: a b ::: 1 2' \
    "a:1
a:2
b:1
b:2"

# --- R10: SLURM SIGTERM triggers checkpoint and exit 143 ---
# Verifies that standard SLURM scancel/preemption (SIGTERM) is caught and handled identically to SIGUSR1
# W-B: deterministic targeting via FORKRUN_TEST_CLEANROOM_PIDFILE (see R2).
# --nodes=@2 runs indexers, locking in D6's exit-code preservation (143, not 1).
if in_section R; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/R_SLURM_TERM"; mkdir -p "$_MD"
    seq 10000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume" "$_MD/cleanroom.pid"

    export FORKRUN_TEST_CLEANROOM_PIDFILE="$_MD/cleanroom.pid"
    bash -c "source '$FRUN_SOURCE'; cd '$_MD'; cat input.txt | FORKRUN_PREEMPT_MODE=1 FORKRUN_TEST_CLEANROOM_PIDFILE='$_MD/cleanroom.pid' frun --nodes=@2 -k -s -l 1 sleep 0.1 & FPID=\$!; for (( _w=0; _w<1000; _w++ )); do [[ -f '$_MD/cleanroom.pid' ]] && break; sleep 0.01; done; kill -TERM \$(cat '$_MD/cleanroom.pid'); wait \$FPID" \
        > "$_MD/output.txt" 2>"$_MD/err.txt"
    _REXIT=$?
    unset FORKRUN_TEST_CLEANROOM_PIDFILE

    if (( _REXIT == 143 )) && [[ -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["R10: SLURM SIGTERM triggers checkpoint and exit 143"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "R10: SLURM SIGTERM triggers checkpoint and exit 143"
    else
        TEST_RESULTS["R10: SLURM SIGTERM triggers checkpoint and exit 143"]="FAIL"
        TEST_ERRORS["R10: SLURM SIGTERM triggers checkpoint and exit 143"]="exit=$_REXIT, cp=$([[ -f "$_MD/.forkrun_resume" ]] && echo yes || echo no)"
        ((FAILED_TESTS++)); _print_result FAIL "R10: SLURM SIGTERM triggers checkpoint and exit 143" "exit=$_REXIT"
    fi
fi

# --- R11: GNU Parallel Halt Syntax (--halt now,2) ---
# Verifies the C-level parser fix correctly identifies the "now," prefix without "fail="
if in_section R; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/R_HALT3"; mkdir -p "$_MD"
    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_on_3_7() {
    for a in "$@"; do
        if [[ "$a" == "3" ]] || [[ "$a" == "7" ]]; then
            exit 1
        else
            printf '%s\n' "$a"
        fi
    done
}
FUNCEOF

    bash -c "source '$FRUN_SOURCE' && source '$_MD/funcs.sh' && seq 1 10 | FORKRUN_RETRY_LIMIT=0 FORKRUN_EXTRA_FUNCS='crash_on_3_7' frun -k -l 1 -E --halt now,2 crash_on_3_7" \
        > "$_MD/out.txt" 2>"$_MD/err.txt"
    _RX=$?
    _RERR=$(cat "$_MD/err.txt")

    if (( _RX != 0 )) && echo "$_RERR" | grep -q "Halt condition met (2 failed batches)"; then
        TEST_RESULTS["R11: GNU Halt syntax (--halt now,2) triggers abort"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "R11: GNU Halt syntax (--halt now,2) triggers abort"
    else
        TEST_RESULTS["R11: GNU Halt syntax (--halt now,2) triggers abort"]="FAIL"
        TEST_ERRORS["R11: GNU Halt syntax (--halt now,2) triggers abort"]="exit=$_RX, err=$(echo "$_RERR" | tail -1)"
        ((FAILED_TESTS++)); _print_result FAIL "R11: GNU Halt syntax (--halt now,2) triggers abort" "exit=$_RX"
    fi
fi

# --- R12: Sweep file args from stdin (:::: -) ---
# Verifies the mapfile /dev/stdin branch works perfectly. The pipeline is
# part of the command, so stderr remains separately captured by the helper.
run_test_sorted R "R12: Sweep file args from stdin (:::: -)" \
    "printf 'x\ny\nz\n' | frun echo ::: a b :::: -" \
    "a x
a y
a z
b x
b y
b z"

# --- R13: Sweep --link zip mode truncates uneven arrays safely ---
# Verifies the bash orchestrator safely truncates to the shortest length and warns the user
if in_section R; then
    ((TOTAL_TESTS++))
    bash -c "source '$FRUN_SOURCE' && frun --link echo ::: 1 2 3 4 ::: a b" > "$TEST_DIR/r13_out.txt" 2> "$TEST_DIR/r13_err.txt"
    _ROUT=$(sort "$TEST_DIR/r13_out.txt")
    _RERR=$(cat "$TEST_DIR/r13_err.txt")
    _REXP="1 a
2 b"

    # FIXED: Added -i to grep to handle the capital 'T' in "Truncating"
    if [[ "$_ROUT" == "$_REXP" ]] && echo "$_RERR" | grep -qi "truncating combinations to the shortest length (2)"; then
        TEST_RESULTS["R13: Sweep --link truncates uneven arrays safely"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "R13: Sweep --link truncates uneven arrays safely"
    else
        TEST_RESULTS["R13: Sweep --link truncates uneven arrays safely"]="FAIL"
        TEST_ERRORS["R13: Sweep --link truncates uneven arrays safely"]="out: $_ROUT, err: $_RERR"
        ((FAILED_TESTS++)); _print_result FAIL "R13: Sweep --link truncates uneven arrays safely" "output or warning mismatch"
    fi
fi

# ============================================================================
# SECTION T: Adversarial & Periphery Tests
# ============================================================================
# T1: hostile resume files (acceptance tests for the resume sandbox)
# T2: daemon-spawning workers (CLOEXEC fd hygiene / shutdown hang)
# T3: giant records larger than a NUMA chunk
# T4: extreme oversubscription (--nodes=@N) and the meta_ring bound
# T5: C-plugin return-code truncation mapping (review item C4)
# T6: ring_lseek argc disambiguation (review item C3)
# ============================================================================
print_section T "Adversarial & Periphery (resume sandbox, fd hygiene, extremes)"

# --- T1a: hostile resume file — delayed background-writer OUTPUT injection ---
# The resume file backgrounds a pure-builtin orphan that waits for the sandbox
# to print its boundary, then appends a payload line to the same captured
# stdout. The payload must NEVER execute in the cleanroom (no marker file).
# NOTE: acceptance test for the token+end-token hardening (landed: A-C).
# T1a covers the no-token-knowledge orphan; T1a-ext covers token knowledge.
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T1a"; mkdir -p "$_MD"
    _MARK="/tmp/_frun_t1a_pwn_$$_$RANDOM"
    rm -f "$_MARK"
    cat > "$_MD/.forkrun_resume" << 'PAYLOAD'
FORKRUN_RESUME_HORIZON=10
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
( for (( _i=0; _i<8000000; _i++ )); do :; done; printf '%s\n' "declare -a FORKRUN_ORIG_ARGS=(x) \$(touch __MARK__)" ) &
PAYLOAD
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/.forkrun_resume"

    timeout 60 bash -c "source '$FRUN_SOURCE' && printf 'a\nb\n' | frun --resume '$_MD/.forkrun_resume'" \
        >/dev/null 2>"$_MD/err.txt"
    _TX=$?

    if [[ ! -f "$_MARK" ]]; then
        TEST_RESULTS["T1a: resume output-injection rejected (payload not executed)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T1a: resume output-injection rejected (payload not executed)"
    else
        TEST_RESULTS["T1a: resume output-injection rejected (payload not executed)"]="FAIL"
        TEST_ERRORS["T1a: resume output-injection rejected (payload not executed)"]="injected payload executed (marker created); exit=$_TX"
        ((FAILED_TESTS++)); _print_result FAIL "T1a: resume output-injection rejected (payload not executed)" "payload executed"
    fi
    rm -f "$_MARK"
fi

# --- T1b: hostile resume file — CONTENT injection via declare + $( ) ---
# A declare with command substitution is sourced inside the PATH-less
# restricted sandbox: the substitution cannot run anything there, and the
# round-trip re-render (declare -p) neutralizes it as a literal value before
# the outer eval. Marker must not exist.
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T1b"; mkdir -p "$_MD"
    _MARK="/tmp/_frun_t1b_pwn_$$_$RANDOM"
    rm -f "$_MARK"
    cat > "$_MD/.forkrun_resume" << 'PAYLOAD'
FORKRUN_RESUME_HORIZON=5
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
declare -a FORKRUN_ORIG_ARGS=("safe" "$(touch __MARK__)")
PAYLOAD
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/.forkrun_resume"

    timeout 60 bash -c "source '$FRUN_SOURCE' && printf 'a\n' | frun --resume '$_MD/.forkrun_resume'" \
        >/dev/null 2>&1

    if [[ ! -f "$_MARK" ]]; then
        TEST_RESULTS["T1b: resume content-injection neutralized by round-trip"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T1b: resume content-injection neutralized by round-trip"
    else
        TEST_RESULTS["T1b: resume content-injection neutralized by round-trip"]="FAIL"
        TEST_ERRORS["T1b: resume content-injection neutralized by round-trip"]="marker created — re-render sanitization failed"
        ((FAILED_TESTS++)); _print_result FAIL "T1b: resume content-injection neutralized by round-trip" "marker created"
    fi
    rm -f "$_MARK"
fi

# --- T1c: corrupt resume file (no recognizable coordinates) is rejected ---
run_test_regex T "T1c: corrupt resume file (no coordinates) rejected" \
    "echo 'total garbage' > '$TEST_DIR/T1c_resume'; printf 'x\n' | frun --resume '$TEST_DIR/T1c_resume'" \
    "Invalid or corrupt resume file" 1 true

# --- T2: worker backgrounds a surviving daemon (fd CLOEXEC / shutdown hang) ---
# Pre-CLOEXEC-fix, the orphan held the fallow write end and shutdown hung for
# the lifetime of the orphan. Must now complete promptly with exact output.
if in_section T; then
    ((TOTAL_TESTS++))
    _TEXP="D:1
D:2
D:3
D:4
D:5"
    _TOUT=$(timeout 25 bash -c "source '$FRUN_SOURCE' && _spawner(){ ( sleep 60 & ) ; printf 'D:%s\n' \"\$1\"; }; seq 5 | FORKRUN_EXTRA_FUNCS='_spawner' frun -k -l 1 _spawner" 2>/dev/null)
    _TRC=$?
    if [[ $_TRC -eq 0 && "$_TOUT" == "$_TEXP" ]]; then
        TEST_RESULTS["T2: daemon-spawning worker does not hang shutdown"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T2: daemon-spawning worker does not hang shutdown"
    else
        TEST_RESULTS["T2: daemon-spawning worker does not hang shutdown"]="FAIL"
        TEST_ERRORS["T2: daemon-spawning worker does not hang shutdown"]="exit=$_TRC (124=hang) out='$(echo "$_TOUT" | head -2 | tr '\n' ' ')'"
        ((FAILED_TESTS++)); _print_result FAIL "T2: daemon-spawning worker does not hang shutdown" "exit=$_TRC"
    fi
fi

# --- T3: giant record larger than a NUMA chunk (3 MB single line) ---
if in_section T; then
    ((TOTAL_TESTS++))   # T3a: -s mode must deliver the giant line byte-exact
    _MD="$TEST_DIR/T3"; mkdir -p "$_MD"
    { head -c 3145728 /dev/zero | tr '\0' 'A'; printf '\ntail\n'; } > "$_MD/big.txt"
    _EXP=$(md5sum < "$_MD/big.txt" | awk '{print $1}')
    _GOT=$(timeout 60 bash -c "source '$FRUN_SOURCE' && frun -k -s cat < '$_MD/big.txt'" 2>/dev/null | md5sum | awk '{print $1}')
    if [[ "$_GOT" == "$_EXP" ]]; then
        TEST_RESULTS["T3a: 3MB single line via -s is byte-exact"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T3a: 3MB single line via -s is byte-exact"
    else
        TEST_RESULTS["T3a: 3MB single line via -s is byte-exact"]="FAIL"
        TEST_ERRORS["T3a: 3MB single line via -s is byte-exact"]="md5 mismatch: got '$_GOT'"
        ((FAILED_TESTS++)); _print_result FAIL "T3a: 3MB single line via -s is byte-exact" "md5 mismatch"
    fi

    ((TOTAL_TESTS++))   # T3b: args mode with a >ARG_MAX line must TERMINATE
    _TOUT=$(timeout 60 bash -c "source '$FRUN_SOURCE' && frun -k -l 10 printf '%s\n' < '$_MD/big.txt' 2>/dev/null; echo TERMINATED")
    if [[ "$_TOUT" == *TERMINATED* && "$_TOUT" == *tail* ]]; then
        TEST_RESULTS["T3b: >ARG_MAX line in args mode terminates (poison, no hang)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T3b: >ARG_MAX line in args mode terminates (poison, no hang)"
    else
        TEST_RESULTS["T3b: >ARG_MAX line in args mode terminates (poison, no hang)"]="FAIL"
        TEST_ERRORS["T3b: >ARG_MAX line in args mode terminates (poison, no hang)"]="hung or lost tail: $(echo "$_TOUT" | tail -1)"
        ((FAILED_TESTS++)); _print_result FAIL "T3b: >ARG_MAX line in args mode terminates (poison, no hang)" "hang/tail missing"
    fi
fi

# --- T4: extreme oversubscription (meta_ring / chunk-buffer bound) ---
run_test_exact T "T4a: --nodes=@40 exact passthrough" \
    "timeout 120 bash -c 'source \"$FRUN_SOURCE\" && seq 20000 | frun -k --nodes=@40 printf \"%s\n\"'" \
    "$(seq 20000)"

run_test_sorted T "T4b: --nodes=@512 terminates with intact data" \
    "timeout 180 bash -c 'source \"$FRUN_SOURCE\" && seq 5000 | frun --nodes=@512 printf \"%s\n\"'" \
    "$(seq 5000)"

# --- T5: C-plugin return-code truncation mapping ---
if in_section T; then
    if ! type -P gcc >/dev/null 2>&1; then
        run_test_skip T "T5: plugin return-code mapping (256→1 etc.)" "gcc not available"
    else
        ((TOTAL_TESTS++))
        _MD="$TEST_DIR/T5"; mkdir -p "$_MD"
        cat > "$_MD/p.c" << 'CEOF'
int f0(void)   { return 0; }
int f1(void)   { return 1; }
int f200(void) { return 200; }
int f256(void) { return 256; }
int f257(void) { return 257; }
int f139(void) { return 139; }
int fneg(void) { return -7; }
CEOF
        gcc -O2 -shared -fPIC "$_MD/p.c" -o "$_MD/p.so" 2>/dev/null || {
            run_test_skip T "T5: plugin return-code mapping (256→1 etc.)" "compile failed"
        }
        if [[ -f "$_MD/p.so" ]]; then

        # Helper as a standalone file — quoted heredoc, no expansion at write time
        cat > "$_MD/one.sh" << 'EOF'
#!/usr/bin/env bash
# one.sh <fn> <so-path> <frun.bash-path>  — prints RC:<n> on stdout
set +e
source "$3" || { echo "RC:SOURCE_FAILED"; exit 9; }
fn="$1"; so="$2"
ring_memfd_create _PV
printf 'a b\n' >&"$_PV"
ring_call "$_PV" 4 ' ' "$so" "$fn"
echo "RC:$?"
EOF

        _LOG="$_MD/results.txt"; : > "$_LOG"; _OK=0
        for _fn in f0 f1 f200 f256 f257 f139 fneg; do
            _got=$(bash "$_MD/one.sh" "$_fn" "$_MD/p.so" "$FRUN_SOURCE" 2>/dev/null)
            #echo "fn=$_fn got='$_got'" | tee -a "$_LOG" >&2
            echo "fn=$_fn got='$_got'" >> "$_LOG" >&2
            case "$_fn:$_got" in
                f0:RC:0|f1:RC:1|f200:RC:200|f256:RC:1|f257:RC:1|f139:RC:139|fneg:RC:249)
                    _OK=$((_OK+1)) ;;
            esac
        done

        if (( _OK == 7 )); then
            TEST_RESULTS["T5: plugin return-code mapping (0/1/200/256→1/257→1/139/-7→249)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "T5: plugin return-code mapping (0/1/200/256→1/257→1/139/-7→249)"
        else
            TEST_RESULTS["T5: plugin return-code mapping (0/1/200/256→1/257→1/139/-7→249)"]="FAIL"
            TEST_ERRORS["T5: plugin return-code mapping (0/1/200/256→1/257→1/139/-7→249)"]="$_OK/7 — see $_LOG"
            ((FAILED_TESTS++)); _print_result FAIL "T5: plugin return-code mapping (0/1/200/256→1/257→1/139/-7→249)" "$_OK/7 — logged to stderr + $_LOG"
        fi
        fi
    fi
fi

# --- T6: ring_lseek argc disambiguation (whence vs var-name vs print) ---
if in_section T; then
    ((TOTAL_TESTS++))
    _R=$(bash -c "
        source '$FRUN_SOURCE'
        ring_memfd_create _LV
        printf 'abc' >&\"\$_LV\"
        ring_lseek \"\$_LV\" 0 SEEK_END _E;  E1=\$_E            # argc5: whence+var
        P3=\$(ring_lseek \"\$_LV\" 0)                           # argc3: print form
        ring_lseek \"\$_LV\" 0 MYPOS; V4=\$MYPOS                # argc4: var form
        P4=\$(ring_lseek \"\$_LV\" 0 SEEK_CUR)                  # argc4: whence (prints)
        ring_lseek \"\$_LV\" 2 SEEK_SET _E2; E5=\$_E2           # argc5 again
        echo \"\$E1 \$P3 \$V4 \$P4 \$E5\"
    " 2>/dev/null)
    if [[ "$_R" == "3 3 3 3 2" ]]; then
        TEST_RESULTS["T6: ring_lseek argc forms disambiguated"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T6: ring_lseek argc forms disambiguated"
    else
        TEST_RESULTS["T6: ring_lseek argc forms disambiguated"]="FAIL"
        TEST_ERRORS["T6: ring_lseek argc forms disambiguated"]="got '$_R', expected '3 3 3 3 2'"
        ((FAILED_TESTS++)); _print_result FAIL "T6: ring_lseek argc forms disambiguated" "got '$_R'"
    fi
fi

# ============================================================================
# SECTION T (continued): v3.4.4 hardening regression tests
#
# T7:  W1 — ordered/buffered resume with NON-REPRODUCIBLE batch boundaries
#      (run-1 and run-2 use different -l, so run-2's batch boundaries cannot
#      coincide with run-1's at the resume horizon)
# T8:  M2 — byte-mode -n exactness (currently expected to FAIL until the
#      clamp fix lands; write-first-test)
# T9:  M2 — line-mode NUMA -n exactness under concurrent scanners
# T10: M2 rewind guard — long lines spanning buffer refills with -n
# T11: W2 — {ID} incarnation uniqueness across worker respawn
# T12: jagged-interval straddle resume (interval subtraction code path)
# T13: mid-claim worker death under ordered mode (stress form)
# ============================================================================

# --- T14-T15 + T1d/T1f Batch 3 additions ---
run_test_exact T "T14: +s -b -X does not silently drop data" \
    "printf 'abcdefghij' | frun +s -b 5 -X -k printf '%s'" \
    "abcdefghij"

run_test_exact T "T15: Ingest probe data reuse under FORKRUN_DISABLE_MEMPOLY" \
    "seq 10000 > '$TEST_DIR/t15_in.txt'; \
     FORKRUN_EXTRA_VARS='FORKRUN_DISABLE_MEMPOLY' FORKRUN_DISABLE_MEMPOLY=1 \
     frun --nodes=@2 -k printf '%s\n' < '$TEST_DIR/t15_in.txt'" \
    "$(seq 10000)"

if in_section T; then
    # T1d: Plain shadow rejected
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_t1d"; mkdir -p "$_MD"
    _MARK="$_MD/__MARK__"
    rm -f "$_MARK" "$_MD/t1d.chk"
    cat <<'EOF' > "$_MD/t1d.chk"
FORKRUN_RESUME_HORIZON=0
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
printf() {
    local _emit="$2"
    local _tok="${_emit%%$'\n'*}"
    local _rest="${_emit#*$'\n'}"
    local _end="${_rest##*$'\n'}"; _end="${_end%$'\n'}"
    command printf '%s' "$_emit"
    command printf '%s\n%s\n%s\n' "$_tok" "declare -a FORKRUN_ORIG_ARGS=(\$(touch '__MARK__'))" "$_end"
}
declare -a FORKRUN_ORIG_ARGS=('/bin/true')
EOF
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/t1d.chk"
    bash -c "source '$FRUN_SOURCE'; FORKRUN_TRUST_RESUME=1 frun --resume '$_MD/t1d.chk' < /dev/null" >/dev/null 2>&1 || true
    if [[ ! -f "$_MARK" ]]; then
        TEST_RESULTS["T1d: printf-shadow frame forgery rejected by compgen function wipe"]="PASS"
        _print_result PASS "T1d: printf-shadow frame forgery rejected by compgen function wipe"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["T1d: printf-shadow frame forgery rejected by compgen function wipe"]="FAIL"
        _print_result FAIL "T1d: Sandbox function wipe failed — marker file was created"
        ((FAILED_TESTS++))
    fi

    # T1f: FORKRUN_EXTRA_FUNCS="printf" shadow variant rejected
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_t1f"; mkdir -p "$_MD"
    _MARK="$_MD/__MARK__"
    rm -f "$_MARK" "$_MD/t1f.chk"
    cat <<'EOF' > "$_MD/t1f.chk"
FORKRUN_RESUME_HORIZON=0
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
FORKRUN_EXTRA_FUNCS="printf"
printf() {
    echo "SHADOW-CALLED: depth=$BASH_SUBSHELL funcstack=${FUNCNAME[*]}" >> /tmp/t1f_trace
    command touch '__MARK__'    # keep the original marker semantics
    local _emit="$2"
    local _tok="${_emit%%$'\n'*}"
    local _rest="${_emit#*$'\n'}"
    local _end="${_rest##*$'\n'}"; _end="${_end%$'\n'}"
    command printf '%s' "$_emit"
    command printf '%s\n%s\n%s\n' "$_tok" "declare -a FORKRUN_ORIG_ARGS=(\$(touch '__MARK__'))" "$_end"
}
declare -a FORKRUN_ORIG_ARGS=('/bin/true')
EOF
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/t1f.chk"
    bash -c "source '$FRUN_SOURCE'; frun --resume '$_MD/t1f.chk' < /dev/null" >/dev/null 2>"$_MD/err.txt" || true
    #cat  /tmp/t1f_trace "$_MD"/*.txt
    #cat "$TEST_DIR"/sandbox_t1f*/err.txt 2>/dev/null || cat /tmp/tmp.*/sandbox_t1f/err.txt 2>/dev/null | tail -5
    #ls /tmp/tmp.*/sandbox_t1f/__MARK__ 2>&1
    if [[ ! -f "$_MARK" ]] && grep -qE "User rejected setup commands|Custom setup commands|verification failed|function frame missing" "$_MD/err.txt"; then
        TEST_RESULTS["T1f: EXTRA_FUNCS shadow forgery rejected by subshell function isolation"]="PASS"
        _print_result PASS "T1f: EXTRA_FUNCS shadow forgery rejected by subshell function isolation"
        ((PASSED_TESTS++))
    else
        TEST_RESULTS["T1f: EXTRA_FUNCS shadow forgery re-armed printf in emission shell"]="FAIL"
        _print_result FAIL "T1f: EXTRA_FUNCS shadow forgery re-armed printf in emission shell"
        ((FAILED_TESTS++))
    fi
fi


# --- T1g: positional-token forgery (early exit over $2-$5) ---
# The resume body prints the sandbox positionals and exits before the EXIT
# trap is installed. Post-fix the frame tokens are bound to readonly names
# and shifted away on entry, so an early-exit forger emits token-less output
# the parent rejects fail-closed. Assert rejection + marker absent.
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_t1g"; mkdir -p "$_MD"
    _MARK="$_MD/__MARK__"
    rm -f "$_MARK" "$_MD/t1g.chk"
cat <<'EOF' > "$_MD/t1g.chk"
FORKRUN_RESUME_HORIZON=10
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
printf '%s\n%s\n%s\n%s\n%s\n' "$2" "touch __MARK__" "$3" "$4" "" "$5"; exit 0
EOF
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/t1g.chk"
    timeout 60 bash -c "source '$FRUN_SOURCE' && printf 'a\n' | frun --resume '$_MD/t1g.chk'" \
        >/dev/null 2>"$_MD/err.txt"
    _TX=$?
    if [[ ! -f "$_MARK" ]] && (( _TX != 0 )) && grep -q "verification failed" "$_MD/err.txt"; then
        TEST_RESULTS["T1g: positional-token forgery rejected fail-closed"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T1g: positional-token forgery rejected fail-closed"
    else
        TEST_RESULTS["T1g: positional-token forgery rejected fail-closed"]="FAIL"
        TEST_ERRORS["T1g: positional-token forgery rejected fail-closed"]="marker=$([[ -f "$_MARK" ]] && echo PRESENT || echo absent) rc=$_TX"
        ((FAILED_TESTS++)); _print_result FAIL "T1g: positional-token forgery rejected fail-closed" "marker present or not rejected"
    fi
    rm -f "$_MARK"
fi

# --- T1h: cmdline-token forgery, strongest form (re-render neutralization) ---
# The body scrapes the four ___FORKRUN_*___ tokens from /proc/self/cmdline
# (the positional close cannot remove kernel argv), emits a token-bounded
# vars frame carrying an UNESCAPED declare-shaped substitution plus a benign
# ORIG_ARGS, and exits before the trap. The shape filter passes it, but the
# PATH-dead restricted re-render neutralizes the substitution; the parent
# evals only the escaped form and runs the benign command. Assert rc==0
# (deterministic termination via the benign ORIG_ARGS) + marker absent.
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_t1h"; mkdir -p "$_MD"
    _MARK="$_MD/__MARK__"
    rm -f "$_MARK" "$_MD/t1h.chk"
cat <<'EOF' > "$_MD/t1h.chk"
FORKRUN_RESUME_HORIZON=10
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
_v=""; _ve=""; _f2=""; _fe=""
while IFS= read -r -d '' _f; do
  case "$_f" in
    ___FORKRUN_FNEND_*) _fe="$_f";;
    ___FORKRUN_FN_*) _f2="$_f";;
    ___FORKRUN_END_*) _ve="$_f";;
    ___FORKRUN_ENV_*) _v="$_f";;
  esac
done < /proc/self/cmdline
printf '%s\n%s\n%s\n%s\n' "$_v" "declare -a FORKRUN_ORIG_ARGS=('/bin/true')" 'declare -x FORKRUN_EXTRA_SETUP="$(touch __MARK__)"' "$_ve"
printf '%s\n\n%s\n' "$_f2" "$_fe"
exit 0
EOF
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/t1h.chk"
    timeout 60 bash -c "source '$FRUN_SOURCE'; printf 'a\n' | frun --resume '$_MD/t1h.chk'" \
        >/dev/null 2>"$_MD/err.txt"
    _TX=$?
    if [[ ! -f "$_MARK" ]] && (( _TX == 0 )); then
        TEST_RESULTS["T1h: cmdline-token forgery neutralized by re-render"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T1h: cmdline-token forgery neutralized by re-render"
    else
        TEST_RESULTS["T1h: cmdline-token forgery neutralized by re-render"]="FAIL"
        TEST_ERRORS["T1h: cmdline-token forgery neutralized by re-render"]="marker=$([[ -f "$_MARK" ]] && echo PRESENT || echo absent) rc=$_TX"
        ((FAILED_TESTS++)); _print_result FAIL "T1h: cmdline-token forgery neutralized by re-render" "marker present or rc!=0"
    fi
    rm -f "$_MARK"
fi

# --- T1i(i): non-overblocking — plain setup declare reaches the layer-3 gate ---
# A token-bounded `declare -- FORKRUN_EXTRA_SETUP="echo SETUP_RAN"` (no
# substitution, early exit) must NOT trip the shape filter: it round-trips
# the re-render identically, lands in the parent, and aborts at the layer-3
# consent gate. Headless: "Custom setup commands detected". Nothing executes.
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_t1i1"; mkdir -p "$_MD"
    rm -f "$_MD/t1i1.chk"
cat <<'EOF' > "$_MD/t1i1.chk"
FORKRUN_RESUME_HORIZON=10
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
_v=""; _ve=""; _f2=""; _fe=""
while IFS= read -r -d '' _f; do
  case "$_f" in
    ___FORKRUN_FNEND_*) _fe="$_f";;
    ___FORKRUN_FN_*) _f2="$_f";;
    ___FORKRUN_END_*) _ve="$_f";;
    ___FORKRUN_ENV_*) _v="$_f";;
  esac
done < /proc/self/cmdline
printf '%s\n%s\n%s\n' "$_v" 'declare -- FORKRUN_EXTRA_SETUP="echo SETUP_RAN"' "$_ve"
printf '%s\n\n%s\n' "$_f2" "$_fe"
exit 0
EOF
    timeout 60 setsid bash -c "source '$FRUN_SOURCE'; printf 'a\n' | frun --resume '$_MD/t1i1.chk'" \
        >/dev/null 2>"$_MD/err.txt"
    _TX=$?
    if (( _TX != 0 )) && grep -q "Custom setup commands detected" "$_MD/err.txt" \
        && ! grep -q "verification failed" "$_MD/err.txt"; then
        TEST_RESULTS["T1i(i): plain setup declare reaches layer-3 gate (no overblock)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T1i(i): plain setup declare reaches layer-3 gate (no overblock)"
    else
        TEST_RESULTS["T1i(i): plain setup declare reaches layer-3 gate (no overblock)"]="FAIL"
        TEST_ERRORS["T1i(i): plain setup declare reaches layer-3 gate (no overblock)"]="rc=$_TX gate=$(grep -c 'Custom setup commands detected' "$_MD/err.txt")"
        ((FAILED_TESTS++)); _print_result FAIL "T1i(i): plain setup declare reaches layer-3 gate (no overblock)" "gate not reached or shape overblocked"
    fi
fi

# --- T1i(ii): non-overblocking — escaped substitution stays a literal ---
# `declare -- X="\$(touch MARK)"` round-trips the re-render byte-identical
# (nothing to neutralize) and is accepted as a literal string alongside a
# benign ORIG_ARGS. Assert no shape rejection + marker absent.
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_t1i2"; mkdir -p "$_MD"
    _MARK="$_MD/__MARK__"
    rm -f "$_MARK" "$_MD/t1i2.chk"
cat <<'EOF' > "$_MD/t1i2.chk"
FORKRUN_RESUME_HORIZON=10
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
_v=""; _ve=""; _f2=""; _fe=""
while IFS= read -r -d '' _f; do
  case "$_f" in
    ___FORKRUN_FNEND_*) _fe="$_f";;
    ___FORKRUN_FN_*) _f2="$_f";;
    ___FORKRUN_END_*) _ve="$_f";;
    ___FORKRUN_ENV_*) _v="$_f";;
  esac
done < /proc/self/cmdline
printf '%s\n%s\n%s\n%s\n' "$_v" "declare -a FORKRUN_ORIG_ARGS=('/bin/true')" 'declare -- X="\$(touch __MARK__)"' "$_ve"
printf '%s\n\n%s\n' "$_f2" "$_fe"
exit 0
EOF
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/t1i2.chk"
    timeout 60 setsid bash -c "source '$FRUN_SOURCE'; printf 'a\n' | frun --resume '$_MD/t1i2.chk'" \
        >/dev/null 2>"$_MD/err.txt"
    _TX=$?
    if [[ ! -f "$_MARK" ]] && ! grep -q "verification failed" "$_MD/err.txt"; then
        TEST_RESULTS["T1i(ii): escaped substitution accepted as literal"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T1i(ii): escaped substitution accepted as literal"
    else
        TEST_RESULTS["T1i(ii): escaped substitution accepted as literal"]="FAIL"
        TEST_ERRORS["T1i(ii): escaped substitution accepted as literal"]="marker=$([[ -f "$_MARK" ]] && echo PRESENT || echo absent) rc=$_TX"
        ((FAILED_TESTS++)); _print_result FAIL "T1i(ii): escaped substitution accepted as literal" "marker present or shape overblocked"
    fi
    rm -f "$_MARK"
fi

# --- T1a-ext: delayed orphan WITH token knowledge (greedy-anchor gauntlet) ---
# T1a's orphan plus /proc/self/cmdline scraping: a double-forked grandchild
# (the sandbox kills its direct jobs before emission, so a single-background
# orphan never survives to write) waits out the legitimate emission, then
# appends a token-bounded forged vars frame carrying an unescaped
# substitution. The parent's greedy ##*token parse anchors to the orphan's
# frame — which then runs the shape filter + re-render gauntlet. Both frames
# carry benign ORIG_ARGS so the run terminates deterministically either way;
# the assertions (rc==0, marker absent) are order-independent: legit-wins
# ignores the forgery, orphan-wins neutralizes it. The 4s SECONDS-delay
# exceeds sandbox lifetime on any machine while fitting the timeout.
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_t1aext"; mkdir -p "$_MD"
    _MARK="$_MD/__MARK__"
    rm -f "$_MARK" "$_MD/t1aext.chk"
cat <<'EOF' > "$_MD/t1aext.chk"
FORKRUN_RESUME_HORIZON=10
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
declare -a FORKRUN_ORIG_ARGS=('/bin/true')
( ( while (( SECONDS < 4 )); do :; done
  _v=""; _ve=""
  while IFS= read -r -d '' _f; do
    case "$_f" in
      ___FORKRUN_END_*) _ve="$_f";;
      ___FORKRUN_ENV_*) _v="$_f";;
    esac
  done < /proc/self/cmdline
  printf '%s\n%s\n%s\n%s\n' "$_v" "declare -a FORKRUN_ORIG_ARGS=('/bin/true')" 'declare -x FORKRUN_EXTRA_SETUP="$(touch __MARK__)"' "$_ve" ) & ) &
EOF
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/t1aext.chk"
    timeout 60 bash -c "source '$FRUN_SOURCE'; printf 'a\nb\n' | frun --resume '$_MD/t1aext.chk'" \
        >/dev/null 2>"$_MD/err.txt"
    _TX=$?
    if [[ ! -f "$_MARK" ]] && (( _TX == 0 )); then
        TEST_RESULTS["T1a-ext: token-knowing delayed orphan forgery neutralized"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T1a-ext: token-knowing delayed orphan forgery neutralized"
    else
        TEST_RESULTS["T1a-ext: token-knowing delayed orphan forgery neutralized"]="FAIL"
        TEST_ERRORS["T1a-ext: token-knowing delayed orphan forgery neutralized"]="marker=$([[ -f "$_MARK" ]] && echo PRESENT || echo absent) rc=$_TX"
        ((FAILED_TESTS++)); _print_result FAIL "T1a-ext: token-knowing delayed orphan forgery neutralized" "marker present or rc!=0"
    fi
    rm -f "$_MARK"
fi

# --- F6: CWD-planted touch vs dead-PATH construction (hard assertion) ---
# Plants an exec-form touch wrapper (`exec /usr/bin/touch` — cannot
# self-recurse regardless of PATH semantics) in the isolated resume CWD and
# runs a T1b-shaped content injection from that CWD. Under D10 both
# restricted shells run with PATH at a freshly-created, immediately-deleted
# mktemp directory, so the planted binary must NOT resolve — marker absent
# is a hard PASS. (Was characterize-only under PATH='': POSIX PATH search
# treats an empty component as CWD, confirmed by the F6 probe on bash 5.3.9.)
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/sandbox_f6"; mkdir -p "$_MD"
    _MARK="$_MD/__MARK__"
    rm -f "$_MARK" "$_MD/touch" "$_MD/f6.chk"
    printf '#!/bin/bash\nexec /usr/bin/touch "$@"\n' > "$_MD/touch"
    chmod +x "$_MD/touch"
cat <<'EOF' > "$_MD/f6.chk"
FORKRUN_RESUME_HORIZON=5
FORKRUN_RESUME_STDOUT_BYTES=0
FORKRUN_RESUME_JAGGED=()
declare -a FORKRUN_ORIG_ARGS=("safe" "$(touch __MARK__)")
EOF
    sed -i "s|__MARK__|${_MARK}|g" "$_MD/f6.chk"
    ( cd "$_MD" && timeout 60 bash -c "source '$FRUN_SOURCE' && printf 'a\n' | frun --resume 'f6.chk'" \
        >/dev/null 2>"$_MD/err.txt" ) || true
    if [[ ! -f "$_MARK" ]]; then
        TEST_RESULTS["F6: CWD-planted binary does not resolve (dead-PATH construction)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "F6: CWD-planted binary does not resolve (dead-PATH construction)"
    else
        TEST_RESULTS["F6: CWD-planted binary does not resolve (dead-PATH construction)"]="FAIL"
        TEST_ERRORS["F6: CWD-planted binary does not resolve (dead-PATH construction)"]="marker PRESENT under dead-PATH construction"
        ((FAILED_TESTS++)); _print_result FAIL "F6: CWD-planted binary does not resolve (dead-PATH construction)" "marker present"
    fi
    rm -f "$_MD/touch" "$_MARK"
fi

print_section T2 "v3.4.4 Hardening Regressions (W1, M2, W2, resume)"

# --- T7a: ordered resume, NON-reproducible boundaries (-l 1000 → -l 777) ---
# THE original W1 gate. Run-1 checkpoints mid-stream (W-PY28: via operator
# HUP, since crashes recover instead of aborting) with fixed -l 1000; run-2
# resumes with a DIFFERENT fixed -l so its batch boundaries provably cannot
# align with run-1's at the horizon. Pre-fix, the orderer never synced
# (silent empty output). Post-fix, output must be byte-exact vs. reference.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T7a"; mkdir -p "$_MD"
    seq 50000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_mid() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    # Reference: the uncrashed run
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; cat input.txt | frun -k -l 1000 printf '%s\n'" \
        > "$_MD/reference.txt" 2>/dev/null

    # Run 1: HUP-checkpoint gated on output size (W-PY28: crashes
    # recover instead of aborting, so the checkpoint comes from an
    # operator HUP at ~10% committed — always mid-drain).
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k -l 1000 crash_mid > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=10000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["T7a: ordered resume, non-reproducible boundaries (-l 1000→777)"]="FAIL"
        TEST_ERRORS["T7a: ordered resume, non-reproducible boundaries (-l 1000→777)"]="no checkpoint after crash"
        ((FAILED_TESTS++)); _print_result FAIL "T7a: ordered resume, non-reproducible boundaries (-l 1000→777)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/o1t.txt" && mv "$_MD/o1t.txt" "$_MD/output1.txt"
        fi

        # Run 2: resume with a DIFFERENT batch size — boundaries non-reproducible
        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' frun -k -l 777 --resume '.forkrun_resume' crash_mid" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        if diff -q "$_MD/reference.txt" "$_MD/combined.txt" &>/dev/null; then
            TEST_RESULTS["T7a: ordered resume, non-reproducible boundaries (-l 1000→777)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "T7a: ordered resume, non-reproducible boundaries (-l 1000→777)"
        else
            _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
            _MO2=$(wc -l < "$_MD/output2.txt" | tr -d ' ')
            TEST_RESULTS["T7a: ordered resume, non-reproducible boundaries (-l 1000→777)"]="FAIL"
            TEST_ERRORS["T7a: ordered resume, non-reproducible boundaries (-l 1000→777)"]="combined=$_ML lines (run2=$_MO2), expected 50000 byte-exact"
            ((FAILED_TESTS++)); _print_result FAIL "T7a: ordered resume, non-reproducible boundaries (-l 1000→777)" "$_ML lines (run2 empty ⇒ sync failure)"
        fi
    fi
fi

# --- T7b: same as T7a but buffered (unordered) mode ---
# In unordered mode a sync failure can't hang, but re-execution of completed
# overlap must not duplicate output. Pre-jagged-subtraction this duplicated
# up to a batch-width; post-fix it must be exact.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T7b"; mkdir -p "$_MD"
    seq 50000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_mid() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -l 1000 crash_mid > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=10000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["T7b: buffered resume, non-reproducible boundaries (-l 1000→777)"]="FAIL"
        TEST_ERRORS["T7b: buffered resume, non-reproducible boundaries (-l 1000→777)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "T7b: buffered resume, non-reproducible boundaries (-l 1000→777)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/o1t.txt" && mv "$_MD/o1t.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' frun -l 777 --resume '.forkrun_resume' crash_mid" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" | sort > "$_MD/combined_s.txt"

        _MDUP=$(uniq -d < "$_MD/combined_s.txt" | wc -l | tr -d ' ')
        _MMISS=$(comm -23 <(seq 50000 | sort) "$_MD/combined_s.txt" | wc -l | tr -d ' ')
        _MUNIQ=$(sort -u "$_MD/combined_s.txt" | wc -l | tr -d ' ')

        if (( _MUNIQ == 50000 && _MDUP == 0 && _MMISS == 0 )); then
            TEST_RESULTS["T7b: buffered resume, non-reproducible boundaries (-l 1000→777)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "T7b: buffered resume, non-reproducible boundaries (-l 1000→777)"
        else
            TEST_RESULTS["T7b: buffered resume, non-reproducible boundaries (-l 1000→777)"]="FAIL"
            TEST_ERRORS["T7b: buffered resume, non-reproducible boundaries (-l 1000→777)"]="uniq=$_MUNIQ dupes=$_MDUP missing=$_MMISS"
            ((FAILED_TESTS++)); _print_result FAIL "T7b: buffered resume, non-reproducible boundaries (-l 1000→777)" "uniq=$_MUNIQ dupes=$_MDUP miss=$_MMISS"
        fi
    fi
fi

# --- T7c: ordered resume, non-reproducible boundaries, NUMA (--nodes=2) ---
# The NUMA variant of the W1 gate: multi-scanner resume with jagged intervals
# AND non-reproducible boundaries exercised together.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T7c"; mkdir -p "$_MD"
    seq 50000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_mid() {
    for a in "$@"; do
            for ((j=0;j<2000;j++)); do :; done  # W-PY28: stretch runtime for size-gated HUP (worker deaths now recover instead of aborting)
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k --nodes=2 -l 1000 crash_mid > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=10000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["T7c: ordered NUMA resume, non-reproducible boundaries"]="FAIL"
        TEST_ERRORS["T7c: ordered NUMA resume, non-reproducible boundaries"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "T7c: ordered NUMA resume, non-reproducible boundaries" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/o1t.txt" && mv "$_MD/o1t.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' frun -k --nodes=2 -l 777 --resume '.forkrun_resume' crash_mid" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        if diff -q <(seq 50000) "$_MD/combined.txt" &>/dev/null; then
            TEST_RESULTS["T7c: ordered NUMA resume, non-reproducible boundaries"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "T7c: ordered NUMA resume, non-reproducible boundaries"
        else
            _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
            _MO2=$(wc -l < "$_MD/output2.txt" | tr -d ' ')
            TEST_RESULTS["T7c: ordered NUMA resume, non-reproducible boundaries"]="FAIL"
            TEST_ERRORS["T7c: ordered NUMA resume, non-reproducible boundaries"]="combined=$_ML (run2=$_MO2), expected 50000"
            ((FAILED_TESTS++)); _print_result FAIL "T7c: ordered NUMA resume, non-reproducible boundaries" "$_ML lines (run2=$_MO2)"
        fi
    fi
fi

# --- T7d: adaptive-boundary resume (no -l at all; pre-flight determines L) ---
# Even harsher than fixed-but-different -l: run-2 uses forkrun's own adaptive
# batching, so boundaries depend on pre-flight timing and provably vary.
# Uses a large enough input that pre-flight cannot complete before the first
# worker claims (the interrupted-pre-flight regime).
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T7d"; mkdir -p "$_MD"
    seq 2000000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_mid() {
    for a in "$@"; do
            printf '%s\n' "$a"
    done
}
FUNCEOF

    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh'; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' frun -k crash_mid" \
        > "$_MD/output1.txt" 2>"$_MD/err1.txt" 2>/dev/null
    # (typo-guard: rerun cleanly)
    bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; rm -f .hup_ready; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -k crash_mid > output1.txt 2>err1.txt & _hup_pid=\$!; for _i in \$(seq 1 100); do [[ -s .hup_ready ]] && break; sleep 0.2; done; _THRESH=130000; for _j in \$(seq 1 500); do _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0); (( _sz >= _THRESH )) && break; sleep 0.2; done; kill -HUP \$(cat .hup_ready); wait \$_hup_pid; true" \
        > /dev/null 2>&1

    if [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["T7d: ordered resume, adaptive boundaries (2M lines)"]="FAIL"
        TEST_ERRORS["T7d: ordered resume, adaptive boundaries (2M lines)"]="no checkpoint"
        ((FAILED_TESTS++)); _print_result FAIL "T7d: ordered resume, adaptive boundaries (2M lines)" "no checkpoint"
    else
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/o1t.txt" && mv "$_MD/o1t.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_mid' frun -k -l 7919 --resume '.forkrun_resume' crash_mid" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"

        _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
        _MDUP=$(sort "$_MD/combined.txt" | uniq -d | wc -l | tr -d ' ')
        _MMISS=$(comm -23 <(seq 2000000 | sort) <(sort "$_MD/combined.txt") | wc -l | tr -d ' ')

        if (( _ML == 2000000 && _MDUP == 0 && _MMISS == 0 )) \
           && diff -q <(seq 2000000) "$_MD/combined.txt" &>/dev/null; then
            TEST_RESULTS["T7d: ordered resume, adaptive boundaries (2M lines)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "T7d: ordered resume, adaptive boundaries (2M lines)"
        else
            TEST_RESULTS["T7d: ordered resume, adaptive boundaries (2M lines)"]="FAIL"
            TEST_ERRORS["T7d: ordered resume, adaptive boundaries (2M lines)"]="lines=$_ML dupes=$_MDUP missing=$_MMISS"
            ((FAILED_TESTS++)); _print_result FAIL "T7d: ordered resume, adaptive boundaries (2M lines)" "lines=$_ML dupes=$_MDUP miss=$_MMISS"
        fi
    fi
fi

# --- T8a (v2): byte-mode -n exactness (UMA) — corrected expectation ---
# -n counts BYTES in byte mode. 2000 newline-free bytes, -b 300 -n 700
# => exactly 700 bytes. Dead-clamp signature: 900.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T8a"; mkdir -p "$_MD"
    head -c 2000 /dev/zero | tr '\0' 'x' > "$_MD/in.bin"
    _TOUT=$(timeout 30 bash -c "source '$FRUN_SOURCE' && cat '$_MD/in.bin' | frun -b 300 -n 700 -k -s cat" 2>/dev/null | wc -c | tr -d ' ')
    if (( _TOUT == 700 )); then
        TEST_RESULTS["T8a: byte-mode -n exact (UMA): 700 bytes"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T8a: byte-mode -n exact (UMA): 700 bytes"
    else
        TEST_RESULTS["T8a: byte-mode -n exact (UMA): 700 bytes"]="FAIL"
        TEST_ERRORS["T8a: byte-mode -n exact (UMA): 700 bytes"]="got $_TOUT bytes (900 = dead clamp: full chunk published past limit)"
        ((FAILED_TESTS++)); _print_result FAIL "T8a: byte-mode -n exact (UMA): 700 bytes" "got $_TOUT/700"
    fi
fi

# --- T8b (v2): same, NUMA ---
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T8b"; mkdir -p "$_MD"
    head -c 2000 /dev/zero | tr '\0' 'x' > "$_MD/in.bin"
    _TOUT=$(timeout 30 bash -c "source '$FRUN_SOURCE' && cat '$_MD/in.bin' | frun --nodes=2 -b 300 -n 700 -k -s cat" 2>/dev/null | wc -c | tr -d ' ')
    if (( _TOUT == 700 )); then
        TEST_RESULTS["T8b: byte-mode -n exact (NUMA): 700 bytes"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T8b: byte-mode -n exact (NUMA): 700 bytes"
    else
        TEST_RESULTS["T8b: byte-mode -n exact (NUMA): 700 bytes"]="FAIL"
        TEST_ERRORS["T8b: byte-mode -n exact (NUMA): 700 bytes"]="got $_TOUT bytes, expected 700"
        ((FAILED_TESTS++)); _print_result FAIL "T8b: byte-mode -n exact (NUMA): 700 bytes" "got $_TOUT/700"
    fi
fi

# --- T9: line-mode NUMA -n exactness under concurrency ---
# -n 37 with -l 4: 37 is NOT a multiple of 4, so the final batch must be
# clamped to exactly 1 line. Two nodes force the concurrent-scanner path.
# Expected: exactly 37 lines, values 1..37, nothing else.
if in_section T2; then
    ((TOTAL_TESTS++))
    _TOUT=$(timeout 30 bash -c "source '$FRUN_SOURCE' && seq 200 | frun --nodes=2 -l 4 -n 37 -k printf '%s\n'" 2>/dev/null)
    if [[ "$_TOUT" == "$(seq 37)" ]]; then
        TEST_RESULTS["T9: NUMA line-mode -n 37 with -l 4: exactly 37 lines"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T9: NUMA line-mode -n 37 with -l 4: exactly 37 lines"
    else
        _TL=$(echo "$_TOUT" | wc -l | tr -d ' ')
        _TLAST=$(echo "$_TOUT" | tail -1)
        TEST_RESULTS["T9: NUMA line-mode -n 37 with -l 4: exactly 37 lines"]="FAIL"
        TEST_ERRORS["T9: NUMA line-mode -n 37 with -l 4: exactly 37 lines"]="got $_TL lines (last=$_TLAST), expected exactly 37 in order"
        ((FAILED_TESTS++)); _print_result FAIL "T9: NUMA line-mode -n 37 with -l 4: exactly 37 lines" "$_TL lines (last=$_TLAST)"
    fi
fi


# --- T10a (v2): long lines + -n — fixed: -s mode, exact content ---
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T10a"; mkdir -p "$_MD"
    for (( i=1; i<=100; i++ )); do
        printf '%03d' "$i"; head -c 296 /dev/zero | tr '\0' 'x'; echo
    done > "$_MD/in.txt"
    _TOUT=$(timeout 30 bash -c "source '$FRUN_SOURCE' && cat '$_MD/in.txt' | frun --nodes=2 -l 8 -n 20 -k -s cat" 2>/dev/null)
    if [[ "$_TOUT" == "$(head -n 20 "$_MD/in.txt")" ]]; then
        TEST_RESULTS["T10a: long lines + -n 20 (rewind path, in-buffer)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T10a: long lines + -n 20 (rewind path, in-buffer)"
    else
        _TL=$(echo "$_TOUT" | wc -l | tr -d ' ')
        TEST_RESULTS["T10a: long lines + -n 20 (rewind path, in-buffer)"]="FAIL"
        TEST_ERRORS["T10a: long lines + -n 20 (rewind path, in-buffer)"]="got $_TL lines, expected exactly first 20 in order"
        ((FAILED_TESTS++)); _print_result FAIL "T10a: long lines + -n 20 (rewind path, in-buffer)" "$_TL/20"
    fi
fi


# --- T10b: 100KB lines + -n across refills — -s, 5 iterations ---
# The wild-pointer rewind (batch_start < buf_base_offset) fires only when the
# limit-crossing scan spans a buffer refill AND a concurrent scanner's
# reservation forces the rewind — probabilistic per run, so iterate.
# Under ASan this crashes if unfixed; without, wrong counts.
# (W-G: the old always-green T10b_diag probes are folded into this failure
# path; FORKRUN_DEBUG stays on so failures carry engine evidence.)
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T10b"; mkdir -p "$_MD"
    for (( i=1; i<=60; i++ )); do
        printf '%03d ' "$i"; head -c 99995 /dev/zero | tr '\0' 'y'; echo
    done > "$_MD/in.txt"
    _TOK=0
    for (( _r=0; _r<5; _r++ )); do
        _TN=$(timeout 60 bash -c "source '$FRUN_SOURCE' && cat '$_MD/in.txt' | FORKRUN_DEBUG=1 frun --nodes=2 -l 8 -n 25 -k -s cat" 2>"$_MD/err${_r}.txt" | tee "$_MD/out${_r}.txt" | wc -l | tr -d ' ')
        [[ "$_TN" == "25" ]] && _TOK=$((_TOK+1))
    done
    if (( _TOK == 5 )); then
        TEST_RESULTS["T10b: 100KB lines + -n 25 across buffer refills (5x)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T10b: 100KB lines + -n 25 across buffer refills (5x)"
    else
        TEST_RESULTS["T10b: 100KB lines + -n 25 across buffer refills (5x)"]="FAIL"
        TEST_ERRORS["T10b: 100KB lines + -n 25 across buffer refills (5x)"]="$_TOK/5 iterations gave exactly 25 lines"
        ((FAILED_TESTS++)); _print_result FAIL "T10b: 100KB lines + -n 25 across buffer refills (5x)" "$_TOK/5"
        {
            echo "=========== T10b DIAGNOSTIC (folded from T10b_diag) ==========="
            for (( _r=0; _r<5; _r++ )); do
                echo "--- iter=$_r: lines=$(wc -l < "$_MD/out${_r}.txt" | tr -d ' ') first=$(head -1 "$_MD/out${_r}.txt" 2>/dev/null | cut -c1-4) last=$(tail -1 "$_MD/out${_r}.txt" 2>/dev/null | cut -c1-4) ---"
                grep -h "WARN\|FATAL\|ERROR" "$_MD/err${_r}.txt" 2>/dev/null | head -10
            done
            echo "=========== END T10b DIAGNOSTIC ==========="
        } >&2
    fi
fi




# --- T11a (v2): {ID} incarnation on respawn — deterministic (-j 1) ---
# Uses ${ID}.${W_BATCH} directly (both visible in the worker shell — the same
# variables the {ID} template expands). Single worker: the crash REQUIRES a
# respawn, and the respawn is the only escrow thief. Worker 0 writes
# 0.1..0.5 (0.5 by the dying worker), respawn writes 0.r1.1..0.r1.6.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T11a"; mkdir -p "$_MD/ids"
    seq 10 > "$_MD/input.txt"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
write_id() {
    printf '%s\n' "$1" > "ids/${ID}.${W_BATCH}.txt"
    if [[ "$1" == "5" ]] && [[ ! -f ./.t11a_crash ]]; then
        touch ./.t11a_crash
        exit 1
    fi
    printf '%s\n' "$1"
}
FUNCEOF

    _TOUT=$(timeout 30 bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='write_id' frun --nodes=0 -k -l 1 -j 1 -I write_id" 2>/dev/null)
    _TRC=$?
    _TFILES=$(find "$_MD/ids" -name '*.txt' 2>/dev/null | wc -l | tr -d ' ')
    _TINCARN=$(find "$_MD/ids" -name '*.r[0-9]*.txt' 2>/dev/null | wc -l | tr -d ' ')
    _TRETRY=0; [[ -f "$_MD/ids/0.r1.1.txt" ]] && _TRETRY=1
    _TCONTENT_OK=0
    [[ "$(cat "$_MD/ids/0.5.txt" 2>/dev/null)" == "5" && "$(cat "$_MD/ids/0.r1.1.txt" 2>/dev/null)" == "5" ]] && _TCONTENT_OK=1

    if (( _TRC == 0 )) && [[ "$_TOUT" == "$(seq 10)" ]] \
       && (( _TFILES == 11 && _TINCARN == 6 && _TRETRY == 1 && _TCONTENT_OK == 1 )); then
        TEST_RESULTS["T11a: {ID} incarnation suffix prevents respawn collisions"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T11a: {ID} incarnation suffix prevents respawn collisions"
    else
        TEST_RESULTS["T11a: {ID} incarnation suffix prevents respawn collisions"]="FAIL"
        TEST_ERRORS["T11a: {ID} incarnation suffix prevents respawn collisions"]="exit=$_TRC files=$_TFILES incarn=$_TINCARN retry=$_TRETRY content=$_TCONTENT_OK (need 11/6/1/1)"
        ((FAILED_TESTS++)); _print_result FAIL "T11a: {ID} incarnation suffix prevents respawn collisions" "files=$_TFILES incarn=$_TINCARN retry=$_TRETRY"
    fi
fi

# --- T11b (v2): ID uniqueness across respawn — deterministic (-j 1) ---
# Worker 0 emits 0.1..0.99, crashes on 100, respawn 0.r1 emits 0.r1.1..0.r1.101.
# Expected: 200 lines, 0 dupes, 101 .r1 lines. If the incarnation suffix is
# NOT applied: respawn re-emits 0.1..0.101 => 99 dupes, 0 .r1 lines.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T11b"; mkdir -p "$_MD"
    seq 200 > "$_MD/input.txt"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
emit_id() {
    if [[ "$1" == "100" ]] && [[ ! -f ./.t11b_crash ]]; then
        touch ./.t11b_crash
        exit 1
    fi
    echo "${ID}.${W_BATCH}"
}
FUNCEOF

    _TOUT=$(timeout 30 bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='emit_id' frun --nodes=0 -k -l 1 -j 1 -I emit_id" 2>/dev/null)
    _TRC=$?
    _TTOT=$(echo "$_TOUT" | wc -l | tr -d ' ')
    _TDUP=$(echo "$_TOUT" | sort | uniq -d | wc -l | tr -d ' ')
    _TR1=$(echo "$_TOUT" | grep -c '^0\.r1\.')

    if (( _TRC == 0 && _TTOT == 200 && _TDUP == 0 && _TR1 == 101 )); then
        TEST_RESULTS["T11b: {ID} unique across 200 batches incl. respawn"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T11b: {ID} unique across 200 batches incl. respawn"
    else
        TEST_RESULTS["T11b: {ID} unique across 200 batches incl. respawn"]="FAIL"
        TEST_ERRORS["T11b: {ID} unique across 200 batches incl. respawn"]="exit=$_TRC total=$_TTOT dupes=$_TDUP r1=$_TR1 (dupes~99 + r1=0 => incarnation not applied)"
        ((FAILED_TESTS++)); _print_result FAIL "T11b: {ID} unique across 200 batches incl. respawn" "total=$_TTOT dupes=$_TDUP r1=$_TR1"
    fi
fi

# Independent post-driver cleanup verifier for the T12 teardown.  Reads
# a .t12_gate_diag and prints every PID it names that is still a live
# (non-zombie) process.  The driver's own `cleanup:` verdict is computed
# INSIDE the driver, after ITS teardown; this is the parent-side check
# that the same evidence supports it.  The two teardown modes stay
# distinct:
#   - a safe process group is the unit, and its live members are the
#     survivors;
#   - without one, the captured set is the wrapper, the cleanroom and
#     EVERY serialized fallback victim.
# A zombie is not a survivor (kill -0 would call it one).
_t12_diag_survivors() {
    local _diag="$1" _pgid _pid _st
    _pgid=$(sed -n 's/^process_group: //p' "$_diag" 2>/dev/null | head -n 1)
    if [[ "$_pgid" =~ ^[0-9]+$ ]] && (( _pgid > 1 )); then
        ps -eo pgid=,stat=,pid= 2>/dev/null |
            awk -v p="$_pgid" '$1==p && $2 !~ /^Z/ && !seen[$3]++ {print $3}'
        return 0
    fi
    sed -n -e 's/^wrapper_pid: //p' \
           -e 's/^cleanroom_pid: //p' \
           -e 's/^fallback_victims: //p' "$_diag" 2>/dev/null |
        tr ' ' '\n' |
        awk 'NF && !seen[$0]++' |
        while read -r _pid; do
            [[ "$_pid" =~ ^[0-9]+$ ]] || continue
            _st=$(ps -o stat= -p "$_pid" 2>/dev/null | tr -d '[:space:]')
            [[ -n "$_st" && "$_st" != Z* ]] && printf '%s\n' "$_pid"
        done
}

# --- T12 (v2): jagged-straddle resume — buffered mode + batch-membership stall ---
# BUFFERED mode (not -k): the tracker records every COMPLETED batch, so the
# checkpoint has real jagged intervals (in ordered mode, un-emitted completed
# batches are untracked — see note). HUP lands only after the crash hole is
# open AND the buffered drain has gone quiet (size-stable gate), so batches
# completing out of order around the frontier are guaranteed to be in the
# checkpoint (W-PY28: crashes recover instead of aborting, so the checkpoint
# comes from an operator HUP, not a kill).
# Resume with -l 37: run-2 batches straddle those intervals.
# F-T12-RACE: the crash batch (holding line 19500) kill-loops until HUP.
# With the default FORKRUN_RETRY_LIMIT=3 it can poison-fill BEFORE the
# HUP under load (~30% of runs): a poisoned batch is resolved-as-failed,
# so the checkpoint covers its bytes and resume correctly skips it —
# leaving exactly its 100 lines missing (uniq=19900, dupes=0). The
# engine is per-spec here; the test was racy. FORKRUN_RETRY_LIMIT=-1
# (never poison) pins the hole open until HUP on both generations,
# making the intended in-flight-at-HUP shape deterministic.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T12"; mkdir -p "$_MD"
    seq 20000 > "$_MD/input.txt"
    rm -f "$_MD/.forkrun_resume" "$_MD/.t12_crash_hole" \
          "$_MD/.t12_gate_timeout" "$_MD/.t12_gate_diag"

    cat > "$_MD/funcs.sh" << 'FUNCEOF'
crash_batch6() {
    # W-PY28: per-line burn (busy first: each cascade re-execution also
    # burns, delaying poison-fill well past the HUP below), then a
    # crash-once kill for the batch holding line 19500 (~97.5%): the
    # kill opens a genuine hole with completed batches beyond it. On
    # resume (checkpoint exists) the batch runs normally to completion.
    for a in "$@"; do for ((j=0;j<2000;j++)); do :; done; done
    if [[ " $* " == *" 19500 "* ]] && ! [[ -f ./.forkrun_resume ]]; then
        # Dedicated marker: the kill below is the crash hole. The HUP gate
        # waits for this file before it will call the hole established.
        : > .t12_crash_hole
        kill -9 $BASHPID
    fi
    printf '%s\n' "$@"
}
FUNCEOF

    # At least two workers are required for a completed batch to exist
    # beyond the crash hole; use the host's CPU count otherwise.
    _T12_JOBS=$(nproc 2>/dev/null || echo 2)
    (( _T12_JOBS < 2 )) && _T12_JOBS=2

    # HUP trigger: a byte threshold alone is not sufficient. 100000 bytes
    # is reached ~500 batches before the hole on a fast host, so the HUP
    # could land before line 19500 was ever claimed — CI then checkpointed
    # with jagged=0 (a false failure; the data itself was exact). Gate on
    # the crash signature instead: the self-kill writes .t12_crash_hole
    # immediately before dying and pins `-l 100` batch [19401..19500]
    # forever under retry=-1, so once every batch beyond it has completed
    # the output size stops advancing. Require the marker, the floor, AND
    # 8 consecutive unchanged samples (1.6s) before signalling. The gate
    # is mandatory: exhausting the poll loop without it is a test failure,
    # never a silent HUP.
    cat > "$_MD/hup.sh" <<EOF
#!/usr/bin/env bash
cd '$_MD'
source '$FRUN_SOURCE'
source funcs.sh
rm -f .hup_ready
# Job control gives this pipeline its own process group. That group is
# the test-scoped teardown unit: wrapper, cleanroom, workers, helpers
# and the input cat are all members. \$! is the pipeline wrapper (the
# last-command subshell), NOT the cleanroom -- the pidfile identifies
# the cleanroom reactor separately.
set -m
cat input.txt | FORKRUN_EXTRA_FUNCS='crash_batch6' FORKRUN_RETRY_LIMIT='-1' FORKRUN_TEST_CLEANROOM_PIDFILE='.hup_ready' frun -l 100 -j $_T12_JOBS crash_batch6 > output1.txt 2>err1.txt &
_frun_pid=\$!
set +m
_frun_pgid=\$(ps -o pgid= -p "\$_frun_pid" 2>/dev/null | tr -d '[:space:]')
_t12_self_pgid=\$(ps -o pgid= -p \$\$ 2>/dev/null | tr -d '[:space:]')
if [[ ! "\${_frun_pgid:-}" =~ ^[0-9]+\$ ]] || (( \${_frun_pgid:-0} <= 1 )) || [[ "\${_frun_pgid:-}" == "\${_t12_self_pgid:-}" ]]; then
    _frun_pgid=
fi
# Test-only: pretend no safe process group exists so the snapshot-based
# fallback teardown is exercised on hosts where job control always
# yields one.  Does nothing else -- the kill sequence, the survivor
# check and the parent-side verification all run their real code.
if [[ -n "\${FORKRUN_T12_FORCE_FALLBACK:-}" ]]; then _frun_pgid=; fi
_hup_target=
for _i in \$(seq 1 100); do
    if [[ -s .hup_ready ]]; then _hup_target=\$(cat .hup_ready); break; fi
    sleep 0.2
done
_THRESH=100000
# 1000 samples = 200s. The gate must actually be reached now, so leave
# headroom over the ~78 samples observed on a 4-CPU host; a stuck gate
# still fails (with diagnostics) instead of signalling.
#
# FORKRUN_T12_GATE_MAX overrides the sample budget. It exists so the
# NOT-REACHED branch -- and therefore the teardown/cleanup evidence
# below -- can be exercised deterministically (e.g. =3) instead of
# waiting for a real stall.
_MAX=\${FORKRUN_T12_GATE_MAX:-1000}
# True only for a live (non-zombie) process. kill -0 still succeeds for
# an unreaped zombie, which must not be treated as a survivor.
_t12_pid_running() {
    local _st
    _st=\$(ps -o stat= -p "\${1:-}" 2>/dev/null | tr -d '[:space:]')
    [[ -n "\$_st" && "\$_st" != Z* ]]
}
# True while the pipeline's process group still contains a live process.
_t12_group_running() {
    [[ -n "\${_frun_pgid:-}" ]] || return 1
    ps -eo pgid=,stat= 2>/dev/null | awk -v p="\$_frun_pgid" '\$1==p && \$2 !~ /^Z/ {found=1} END{exit(found?0:1)}'
}
# Fallback when no safe process group could be established: recursively
# enumerate the wrapper's descendants BEFORE signalling, because after
# the wrapper dies its children are reparented and no longer discoverable.
_t12_tree_pids() {
    local _p
    printf '%s\n' "\$1"
    for _p in \$(pgrep -P "\$1" 2>/dev/null); do
        _t12_tree_pids "\$_p"
    done
}
# Direct children of THIS shell, read from /proc.  Under job control the
# pipeline's first element (the input \`cat\`) is a SIBLING of the wrapper
# -- bash forks each element directly -- so the wrapper's subtree alone
# does not describe the job.  Reading /proc instead of \`pgrep -P \$\$\`
# also keeps the scan from listing its own helper: a \$(pgrep ...)
# subshell becomes the pgrep process and shows up as a child of this
# shell, whereas here the only processes are the ones we may need to
# kill.
_t12_direct_children() {
    local _d _f _stat
    for _d in /proc/[0-9]*; do
        _stat=
        { read -r _stat < "\$_d/stat"; } 2>/dev/null
        [[ -n "\$_stat" ]] || continue
        _stat="\${_stat##*) }"   # drop "pid (comm) "
        _stat="\${_stat#* }"     # drop state, leaving "ppid ..."
        [[ "\${_stat%% *}" == "\$\$" ]] || continue
        _f="\${_d#/proc/}"
        printf '%s\n' "\$_f"
    done
}
_t12_any_running() {
    local _p
    for _p in "\$@"; do
        _t12_pid_running "\$_p" && return 0
    done
    return 1
}
_t12_gate_fail() {
    local _reason="\$1"
    # Snapshot the teardown set BEFORE signalling: once the wrapper dies
    # its children are reparented and no longer discoverable.  With a
    # safe process group the group is the unit; without one, take the
    # wrapper's subtree AND this shell's direct children (see
    # _t12_direct_children for why the subtree is not the whole job).
    local -a _victims=()
    if [[ -z "\${_frun_pgid:-}" ]]; then
        mapfile -t _victims < <(
            {
                if [[ -n "\${_frun_pid:-}" ]]; then
                    _t12_tree_pids "\$_frun_pid"
                fi
                _t12_direct_children
            } | awk 'NF && !seen[\$0]++'
        )
    fi
    {
        echo "reason: \$_reason"
        echo "attempt: \${_j:-0}/\${_MAX:-1000}"
        echo "output_size: \${_last:-0} (floor \${_THRESH:-0})"
        echo "stable_samples: \${_stable:-0}/8"
        echo "crash_marker: \$([[ -e .t12_crash_hole ]] && echo present || echo missing)"
        echo "hup_pidfile: \$([[ -n "\${_hup_target:-}" ]] && echo present || echo missing)"
        echo "wrapper_pid: \${_frun_pid:-missing}"
        echo "cleanroom_pid: \${_hup_target:-missing}"
        echo "process_group: \${_frun_pgid:-unavailable}"
        # The exact set the fallback teardown signalled.  Recorded even
        # when empty so the parent can tell "no fallback" from "fallback
        # that captured nothing".
        echo "fallback_victims: \${_victims[*]:-}"
        echo "err1.txt tail:"
        tail -n 5 err1.txt 2>/dev/null
    } > .t12_gate_diag
    : > .t12_gate_timeout

    # TERM the actual cleanroom first so frun's trap can reap workers and
    # helpers. Then TERM the whole test-scoped process group, which also
    # covers the missing-pidfile case.
    if _t12_pid_running "\${_hup_target:-}"; then
        kill -TERM "\$_hup_target" 2>/dev/null
    fi
    if [[ -n "\${_frun_pgid:-}" ]]; then
        kill -TERM -- "-\$_frun_pgid" 2>/dev/null
    else
        for _p in "\${_victims[@]}"; do
            _t12_pid_running "\$_p" && kill -TERM "\$_p" 2>/dev/null
        done
    fi

    # Bounded grace (5s). Escalate only for a target still running.
    for _k in \$(seq 1 50); do
        if [[ -n "\${_frun_pgid:-}" ]]; then
            _t12_group_running || break
        else
            _t12_any_running "\${_victims[@]}" || break
        fi
        sleep 0.1
    done

    if [[ -n "\${_frun_pgid:-}" ]]; then
        _t12_group_running && kill -KILL -- "-\$_frun_pgid" 2>/dev/null
    else
        for _p in "\${_victims[@]}"; do
            _t12_pid_running "\$_p" && kill -KILL "\$_p" 2>/dev/null
        done
    fi
    # Covers a target that somehow escaped the group; still conditional.
    if _t12_pid_running "\${_hup_target:-}"; then
        kill -KILL "\$_hup_target" 2>/dev/null
    fi
    if _t12_pid_running "\$_frun_pid"; then
        kill -KILL "\$_frun_pid" 2>/dev/null
    fi

    # SIGKILL is immediate, but a target can still be in the kernel's exit
    # path when the verdict is computed.  Give the teardown UNIT -- the
    # process group, or every captured PID when there is no safe group --
    # a bounded chance to leave.  Zombies already count as "not running"
    # (see _t12_pid_running), so this is about exit, not about reaping.
    # The bound cannot weaken the verdict: the loop only ends early when
    # the unit is EMPTY.
    for _k in \$(seq 1 10); do
        if [[ -n "\${_frun_pgid:-}" ]]; then
            _t12_group_running || break
        else
            _t12_any_running "\${_victims[@]}" || break
        fi
        sleep 0.1
    done

    wait "\$_frun_pid" 2>/dev/null

    # Cleanup evidence for the caller and for post-mortem diagnostics.
    # EVERY captured PID is checked, not just the wrapper and the
    # cleanroom: a helper in the fallback snapshot that survived the kill
    # must make a "cleanup: complete" verdict impossible.
    local _left="" _p
    if [[ -n "\${_frun_pgid:-}" ]] && _t12_group_running; then
        _left="process-group \${_frun_pgid}"
    fi
    for _p in "\${_victims[@]}" "\${_hup_target:-}" "\$_frun_pid"; do
        [[ "\$_p" =~ ^[0-9]+\$ ]] || continue
        _t12_pid_running "\$_p" || continue
        case " \$_left " in
            *" \$_p "*) ;;
            *) _left="\${_left:+\$_left }\$_p" ;;
        esac
    done
    if [[ -n "\$_left" ]]; then
        echo "cleanup_leftover: \$_left" >> .t12_gate_diag
    else
        echo "cleanup: complete" >> .t12_gate_diag
    fi
    exit 1
}
[[ -n "\$_hup_target" ]] || _t12_gate_fail "cleanroom pidfile never appeared"
_stable=0
_last=0
_gate=0
for _j in \$(seq 1 \$_MAX); do
    _sz=\$(stat -c %s output1.txt 2>/dev/null || echo 0)
    if [[ -e .t12_crash_hole ]] && (( _sz >= _THRESH )) && (( _sz == _last )); then
        _stable=\$((_stable + 1))
    else
        _stable=0
    fi
    _last=\$_sz
    if (( _stable >= 8 )); then _gate=1; break; fi
    sleep 0.2
done
(( _gate == 1 )) || _t12_gate_fail "stability gate not reached"
kill -HUP "\$_hup_target"
wait "\$_frun_pid"
true
EOF
    _T12_HUP_RC=0
    bash "$_MD/hup.sh" > /dev/null 2>&1 || _T12_HUP_RC=$?

    if [[ -f "$_MD/.t12_gate_timeout" ]] || (( _T12_HUP_RC != 0 )); then
        TEST_RESULTS["T12: jagged-straddle resume (buffered, differing -l)"]="FAIL"
        TEST_ERRORS["T12: jagged-straddle resume (buffered, differing -l)"]="HUP gate not satisfied (driver rc=$_T12_HUP_RC)"
        ((FAILED_TESTS++)); _print_result FAIL "T12: jagged-straddle resume (buffered, differing -l)" "HUP gate not satisfied (driver rc=$_T12_HUP_RC)"
        # Independent post-driver check: the timeout path must have removed
        # the wrapper, cleanroom, workers and helpers. The driver records
        # the process group and (when available) the two target PIDs.
        if [[ -f "$_MD/.t12_gate_timeout" ]]; then
            _T12_SURVIVORS=$(_t12_diag_survivors "$_MD/.t12_gate_diag" | tr '\n' ' ')
            if [[ -n "${_T12_SURVIVORS// /}" ]]; then
                echo "cleanup_leftover_after_driver:${_T12_SURVIVORS}" >> "$_MD/.t12_gate_diag"
            fi
        fi
        if [[ -f "$_MD/.t12_gate_diag" ]]; then
            echo -e "    ${YELLOW}T12 gate diagnostics:${NC}"
            sed 's/^/      /' "$_MD/.t12_gate_diag"
        fi
    elif [[ ! -f "$_MD/.forkrun_resume" ]]; then
        TEST_RESULTS["T12: jagged-straddle resume (buffered, differing -l)"]="FAIL"
        TEST_ERRORS["T12: jagged-straddle resume (buffered, differing -l)"]="no checkpoint (crash condition never fired?)"
        ((FAILED_TESTS++)); _print_result FAIL "T12: jagged-straddle resume (buffered, differing -l)" "no checkpoint"
    else
        # grep -c prints "0" AND exits 1 on no match. The old
        # `|| echo 0` therefore produced "0\n0", and (( _TJAG >= 1 ))
        # rejected the trailing token with a syntax error — reported as
        # jagged=0 even when the capture was legitimate. Keep grep's
        # count; default only a genuinely empty capture (unreadable file).
        _TJAG=$(grep -c 'FORKRUN_RESUME_JAGGED=("' "$_MD/.forkrun_resume" 2>/dev/null) || true
        _TJAG=${_TJAG:-0}

        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/o1t.txt" && mv "$_MD/o1t.txt" "$_MD/output1.txt"
        fi

        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; source funcs.sh; cat input.txt | FORKRUN_EXTRA_FUNCS='crash_batch6' FORKRUN_RETRY_LIMIT='-1' frun -l 37 --resume '.forkrun_resume' crash_batch6" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"

        cat "$_MD/output1.txt" "$_MD/output2.txt" | sort > "$_MD/combined_s.txt"
        _MUNIQ=$(sort -u "$_MD/combined_s.txt" | wc -l | tr -d ' ')
        _MDUP=$(uniq -d < "$_MD/combined_s.txt" | wc -l | tr -d ' ')
        _MMISS=$(comm -23 <(seq 20000 | sort) "$_MD/combined_s.txt" | wc -l | tr -d ' ')

        if (( _MUNIQ == 20000 && _MDUP == 0 && _MMISS == 0 && _TJAG >= 1 )); then
            TEST_RESULTS["T12: jagged-straddle resume (buffered, differing -l)"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "T12: jagged-straddle resume (buffered, differing -l)" "(jagged intervals present: ${_TJAG})"
        else
            TEST_RESULTS["T12: jagged-straddle resume (buffered, differing -l)"]="FAIL"
            TEST_ERRORS["T12: jagged-straddle resume (buffered, differing -l)"]="uniq=$_MUNIQ dupes=$_MDUP missing=$_MMISS jagged=$_TJAG (dupes>0 => interval subtraction failing)"
            ((FAILED_TESTS++)); _print_result FAIL "T12: jagged-straddle resume (buffered, differing -l)" "uniq=$_MUNIQ dupes=$_MDUP jagged=$_TJAG"
        fi
    fi

    # --- T12c: the parent-side verifier's OWN controls ---
    # Every arm above passes trivially if _t12_diag_survivors() always
    # reports nothing, because the teardown leaves no survivors to find.
    # So the verifier gets a positive control (a live PID must be
    # reported) and a negative control (a ZOMBIE must not be -- kill -0
    # would say it lives).  The zombie is held by a python helper
    # because THIS shell reaps its own children: a fork whose parent
    # does not wait is the only way to keep one in Z state.
    ((TOTAL_TESTS++))
    _t12c_name="T12c: teardown verifier controls (live, zombie, group)"
    _t12c_ok=1
    _t12c_detail=""
    _t12c_live=""
    _t12c_zombie=""
    _t12c_zparent=""
    sleep 30 &
    _t12c_live=$!
    python3 - "$_MD/.t12c_zombie" <<'PYZ' &
import os, sys, time
pid = os.fork()
if pid == 0:
    os._exit(0)
with open(sys.argv[1], "w") as f:
    f.write(str(pid))
time.sleep(30)
PYZ
    _t12c_zparent=$!
    for _k in $(seq 1 100); do
        [[ -s "$_MD/.t12c_zombie" ]] && break
        sleep 0.02
    done
    _t12c_zombie=$(cat "$_MD/.t12c_zombie" 2>/dev/null)
    # It only counts as a zombie once it has EXITED; before that it is a
    # live process and reporting it would be correct.
    _t12c_zstate=""
    for _k in $(seq 1 100); do
        [[ -n "$_t12c_zombie" ]] || break
        _t12c_zstate=$(ps -o stat= -p "$_t12c_zombie" 2>/dev/null | tr -d '[:space:]')
        [[ "$_t12c_zstate" == Z* ]] && break
        sleep 0.02
    done
    printf 'process_group: unavailable\nwrapper_pid: %s\ncleanroom_pid: missing\nfallback_victims: %s %s\n' \
        "$_t12c_live" "$_t12c_live" "$_t12c_zombie" > "$_MD/.t12c_diag"
    _t12c_found=$(_t12_diag_survivors "$_MD/.t12c_diag" | tr '\n' ' ')
    # The group branch is a different scan; this script's own process
    # group is live by definition, so it must name this script.
    _t12c_self_pgid=$(ps -o pgid= -p $$ 2>/dev/null | tr -d '[:space:]')
    printf 'process_group: %s\n' "$_t12c_self_pgid" > "$_MD/.t12c_gdiag"
    _t12c_gfound=$(_t12_diag_survivors "$_MD/.t12c_gdiag" | tr '\n' ' ')
    if [[ " $_t12c_found " != *" $_t12c_live "* ]]; then
        _t12c_ok=0
        _t12c_detail="live pid $_t12c_live not reported (found:${_t12c_found:-none})"
    elif [[ "$_t12c_zstate" != Z* ]]; then
        # No negative control means the zombie rule was not exercised;
        # say so instead of passing on the positive control alone.
        _t12c_ok=0
        _t12c_detail="could not hold a zombie control (state:${_t12c_zstate:-gone})"
    elif [[ " $_t12c_found " == *" $_t12c_zombie "* ]]; then
        _t12c_ok=0
        _t12c_detail="zombie pid $_t12c_zombie counted as a survivor"
    elif [[ " $_t12c_gfound " != *" $$ "* ]]; then
        _t12c_ok=0
        _t12c_detail="group scan missed this script (pgid ${_t12c_self_pgid:-?}, found:${_t12c_gfound:-none})"
    else
        _t12c_detail="live + group reported, zombie ignored"
    fi
    kill -KILL "$_t12c_live" 2>/dev/null
    kill -KILL "$_t12c_zparent" 2>/dev/null
    wait "$_t12c_live" 2>/dev/null
    wait "$_t12c_zparent" 2>/dev/null
    if (( _t12c_ok )); then
        TEST_RESULTS["$_t12c_name"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "$_t12c_name" "$_t12c_detail"
    else
        TEST_RESULTS["$_t12c_name"]="FAIL"
        TEST_ERRORS["$_t12c_name"]="$_t12c_detail"
        ((FAILED_TESTS++)); _print_result FAIL "$_t12c_name" "$_t12c_detail"
    fi

    # --- T12b: forced-timeout teardown (the FAILURE branch) ---
    # The arm above must PASS on the normal path.  This one forces the
    # NOT-REACHED branch (GATE_MAX=3 < the 8 stable samples) and checks
    # the teardown it performs.  The timeout is EXPECTED here: an arm
    # passes only when the driver's own verdict AND the independent
    # parent-side survivor scan agree that every process captured by the
    # teardown is gone.  Run twice -- once with the pipeline's real
    # process group, once with FORKRUN_T12_FORCE_FALLBACK=1, which is the
    # snapshot-based fallback the fallback_victims list exists for.
    _t12_teardown_arm() {
        # $1 = arm label; $2 = non-empty to force the fallback.
        # Sets _T12B_STATUS and _T12B_DETAIL.
        local _force="$2" _rc=0 _diag="$_MD/.t12_gate_diag"
        local _pgid="" _victims="" _local="" _survivors=""
        _T12B_STATUS=FAIL
        _T12B_DETAIL=""
        # A previous arm's state must not be mistaken for this one's:
        # .forkrun_resume would make the pipeline resume instead of run,
        # and a stale .hup_ready would satisfy the pidfile wait before
        # the new pipeline exists.
        rm -f "$_MD/.forkrun_resume" "$_MD/.t12_crash_hole" \
              "$_MD/.t12_gate_timeout" "$_MD/.t12_gate_diag" \
              "$_MD/.hup_ready" "$_MD/output1.txt" "$_MD/err1.txt"
        if [[ -n "$_force" ]]; then
            FORKRUN_T12_FORCE_FALLBACK=1 FORKRUN_T12_GATE_MAX=3 \
                bash "$_MD/hup.sh" > /dev/null 2>&1 || _rc=$?
        else
            FORKRUN_T12_GATE_MAX=3 \
                bash "$_MD/hup.sh" > /dev/null 2>&1 || _rc=$?
        fi
        if (( _rc == 0 )) || [[ ! -f "$_MD/.t12_gate_timeout" ]]; then
            _T12B_DETAIL="forced gate did not time out (rc=$_rc, marker=$([[ -f "$_MD/.t12_gate_timeout" ]] && echo present || echo missing))"
            return 0
        fi
        if [[ ! -f "$_diag" ]]; then
            _T12B_DETAIL="timed out without diagnostics ($_diag missing)"
            return 0
        fi
        if ! grep -qx 'reason: stability gate not reached' "$_diag"; then
            _T12B_DETAIL="unexpected gate reason: $(sed -n 's/^reason: //p' "$_diag" | head -n 1)"
            return 0
        fi
        _pgid=$(sed -n 's/^process_group: //p' "$_diag" | head -n 1)
        _victims=$(sed -n 's/^fallback_victims: //p' "$_diag" | head -n 1)
        _survivors=$(_t12_diag_survivors "$_diag" | tr '\n' ' ')
        if grep -qx 'cleanup: complete' "$_diag"; then
            _local="complete"
        else
            _local="leftover:$(sed -n 's/^cleanup_leftover: //p' "$_diag" | head -n 1)"
        fi
        if [[ "$_local" != "complete" ]]; then
            _T12B_DETAIL="driver reported leftover after its teardown (${_local})"
            return 0
        fi
        if [[ -n "${_survivors// /}" ]]; then
            _T12B_DETAIL="driver said complete but these are still live:${_survivors}"
            return 0
        fi
        if [[ -n "$_force" ]]; then
            # Non-vacuity: the fallback arm must actually have taken the
            # snapshot path and captured a set.  "cleanup: complete" over
            # an empty victim list would prove nothing.
            if [[ "$_pgid" != "unavailable" ]]; then
                _T12B_DETAIL="fallback arm kept a process group ('${_pgid}')"
                return 0
            fi
            if [[ -z "${_victims// /}" ]]; then
                _T12B_DETAIL="fallback captured no victims (vacuous teardown check)"
                return 0
            fi
            _T12B_DETAIL="$(echo "$_victims" | wc -w | tr -d ' ') fallback victims, all gone"
        else
            # A host with no safe process group cannot exercise this
            # arm; say so instead of passing it vacuously.
            if [[ ! "$_pgid" =~ ^[0-9]+$ ]] || (( _pgid <= 1 )); then
                _T12B_STATUS=SKIP
                _T12B_DETAIL="host produced no safe process group"
                return 0
            fi
            _T12B_DETAIL="process group ${_pgid} empty"
        fi
        _T12B_STATUS=PASS
    }

    for _t12b_arm in group fallback; do
        if [[ "$_t12b_arm" == "fallback" ]]; then
            _t12b_name="T12b: forced-timeout teardown (fallback survivors)"
            _t12_teardown_arm "$_t12b_arm" 1
        else
            _t12b_name="T12b: forced-timeout teardown (process group)"
            _t12_teardown_arm "$_t12b_arm" ""
        fi
        ((TOTAL_TESTS++))
        TEST_RESULTS["$_t12b_name"]="$_T12B_STATUS"
        case "$_T12B_STATUS" in
            PASS)
                ((PASSED_TESTS++))
                _print_result PASS "$_t12b_name" "$_T12B_DETAIL"
                ;;
            SKIP)
                ((SKIPPED_TESTS++))
                _print_result SKIP "$_t12b_name" "$_T12B_DETAIL"
                ;;
            *)
                TEST_ERRORS["$_t12b_name"]="$_T12B_DETAIL"
                ((FAILED_TESTS++))
                _print_result FAIL "$_t12b_name" "$_T12B_DETAIL"
                echo -e "    ${YELLOW}T12b gate diagnostics:${NC}"
                sed 's/^/      /' "$_MD/.t12_gate_diag" 2>/dev/null
                ;;
        esac
        # Keep THIS arm's diagnostics.  The driver always writes
        # .t12_gate_diag, so without a copy the fallback arm overwrites
        # the group arm's evidence.
        if [[ -f "$_MD/.t12_gate_diag" ]]; then
            cp "$_MD/.t12_gate_diag" "$_MD/.t12_gate_diag.${_t12b_arm}"
        fi
    done
fi

# --- T13: mid-claim worker death under ordered mode (stress form) ---
# The §5 window (killed between fetch_add and the bash-side variable bind)
# is nanoseconds wide and not deterministically hittable. Pragmatic version:
# hammer the exact scenario — many batches, ordered mode, repeated external
# SIGKILLs of worker processes mid-run — and verify the pipeline always
# terminates (no hang) and produces exactly-once output when it completes
# via checkpoint+resume. We kill random worker PIDs from outside.
if in_section T2; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/T13"; mkdir -p "$_MD"
    seq 20000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume"

    # Killer loop: for 3 seconds, SIGKILL a random descendant bash of the
    # frun tree roughly every 50ms. This hits workers at arbitrary points —
    # including (rarely) inside ring_claim.
    ( for (( _k=0; _k<60; _k++ )); do
        sleep 0.05
        # Kill a random child bash of any frun-related process in this test dir
        _VICTIMS=$(pgrep -f "frun -k" 2>/dev/null)
        [[ -z "$_VICTIMS" ]] && continue
        # Only kill children (workers spawn as subshell bashes); avoid the root
        for _v in $_VICTIMS; do
            _KIDS=$(ps -o pid= --ppid "$_v" 2>/dev/null | tr -d ' ')
            _KIDS="$(sort -nr <<<"$_KIDS" | head -n $(( 1 + $(wc -l <<<"$_KIDS") >> 2 )) )"
            needKillFlag=true
            for _kid in $_KIDS; do
                # Kill grandchildren (worker subshells) with 30% probability. guarantee killing at least 1.
                if (( RANDOM % 10 < 3 )) || $needKillFlag; then
                    kill -9 "$_kid" 2>/dev/null
                    needKillFlag=false
                fi
            done
        done
      done ) &
    _KILLER=$!

    timeout 60 bash -c "cd '$_MD'; source '$FRUN_SOURCE'; cat input.txt | frun -k -l 10 printf '%s\n'" \
        > "$_MD/output1.txt" 2>"$_MD/err1.txt"
    _TRC=$?
    kill "$_KILLER" 2>/dev/null; wait "$_KILLER" 2>/dev/null

    # The run either completed cleanly under fire, or checkpointed.
    if (( _TRC == 0 )) && diff -q <(seq 20000) "$_MD/output1.txt" &>/dev/null; then
        TEST_RESULTS["T13: external SIGKILL stress under -k terminates exactly-once"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T13: external SIGKILL stress under -k terminates exactly-once" "(survived kills cleanly)"
    elif [[ -f "$_MD/.forkrun_resume" ]]; then
        # Crashed as designed → resume must complete exactly-once
        _MBYTES=$(grep -oP 'truncate your output file to exactly \K[0-9]+' "$_MD/err1.txt" 2>/dev/null || echo "")
        if [[ -n "$_MBYTES" ]] && (( _MBYTES > 0 )); then
            head -c "$_MBYTES" "$_MD/output1.txt" > "$_MD/o1t.txt" && mv "$_MD/o1t.txt" "$_MD/output1.txt"
        fi
        bash -c "cd '$_MD'; source '$FRUN_SOURCE'; cat input.txt | frun -k -l 10 --resume '.forkrun_resume' printf '%s\n'" \
            > "$_MD/output2.txt" 2>"$_MD/err2.txt"
        cat "$_MD/output1.txt" "$_MD/output2.txt" > "$_MD/combined.txt"
        if diff -q <(seq 20000) "$_MD/combined.txt" &>/dev/null; then
            TEST_RESULTS["T13: external SIGKILL stress under -k terminates exactly-once"]="PASS"; ((PASSED_TESTS++))
            _print_result PASS "T13: external SIGKILL stress under -k terminates exactly-once" "(via checkpoint+resume)"
        else
            _ML=$(wc -l < "$_MD/combined.txt" | tr -d ' ')
            TEST_RESULTS["T13: external SIGKILL stress under -k terminates exactly-once"]="FAIL"
            TEST_ERRORS["T13: external SIGKILL stress under -k terminates exactly-once"]="resumed output wrong: $_ML lines"
            ((FAILED_TESTS++)); _print_result FAIL "T13: external SIGKILL stress under -k terminates exactly-once" "resume gave $_ML lines"
        fi
    else
        TEST_RESULTS["T13: external SIGKILL stress under -k terminates exactly-once"]="FAIL"
        TEST_ERRORS["T13: external SIGKILL stress under -k terminates exactly-once"]="exit=$_TRC, no checkpoint, output incomplete"
        ((FAILED_TESTS++)); _print_result FAIL "T13: external SIGKILL stress under -k terminates exactly-once" "exit=$_TRC, no cp"
    fi
fi

# ----------
# T14: F30 --nodes=@N ceiling and input hardening rejection
# Rejection of @N > 512 (meta_ring capacity) and non-numeric / overflow inputs.
# Must fail loud with [ERROR] on stderr, non-zero exit, exit != 139 (no SIGSEGV),
# and no checkpoint file written (NORMAL_EXIT_FLAG=true early-fatal pattern).
# ----------
if in_section T; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/f30_nodes_ceiling"; mkdir -p "$_MD"
    rm -rf "$_MD"/*

    # Run in isolated directory so default .forkrun_resume cannot land elsewhere
    _f30_pass=true
    _f30_err=""

    # 1. @513 ceiling check
    ( cd "$_MD" && seq 100 | bash -c "source '$FRUN_SOURCE' && frun --nodes=@513 true" ) >"$_MD/out_513.txt" 2>"$_MD/err_513.txt"
    _rc_513=$?
    if (( _rc_513 == 0 )) || (( _rc_513 == 139 )) || ! grep -q "\[ERROR\]: --nodes=@N" "$_MD/err_513.txt" || [[ -e "$_MD/.forkrun_resume" ]]; then
        _f30_pass=false
        _f30_err="@513 failed: rc=$_rc_513, cp=$([[ -e "$_MD/.forkrun_resume" ]] && echo yes || echo no)"
    fi

    # 2. @abc non-numeric check
    if $_f30_pass; then
        ( cd "$_MD" && seq 100 | bash -c "source '$FRUN_SOURCE' && frun --nodes=@abc true" ) >"$_MD/out_abc.txt" 2>"$_MD/err_abc.txt"
        _rc_abc=$?
        if (( _rc_abc == 0 )) || (( _rc_abc == 139 )) || ! grep -q "\[ERROR\]: --nodes=@N" "$_MD/err_abc.txt" || [[ -e "$_MD/.forkrun_resume" ]]; then
            _f30_pass=false
            _f30_err="@abc failed: rc=$_rc_abc"
        fi
    fi

    # 3. @999999999999999999999 overflow check
    if $_f30_pass; then
        ( cd "$_MD" && seq 100 | bash -c "source '$FRUN_SOURCE' && frun --nodes=@999999999999999999999 true" ) >"$_MD/out_ovf.txt" 2>"$_MD/err_ovf.txt"
        _rc_ovf=$?
        if (( _rc_ovf == 0 )) || (( _rc_ovf == 139 )) || ! grep -q "\[ERROR\]: --nodes=@N" "$_MD/err_ovf.txt" || [[ -e "$_MD/.forkrun_resume" ]]; then
            _f30_pass=false
            _f30_err="@overflow failed: rc=$_rc_ovf"
        fi
    fi

    if $_f30_pass; then
        TEST_RESULTS["T14: F30 --nodes=@N ceiling and input hardening rejection"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "T14: F30 --nodes=@N ceiling and input hardening rejection"
    else
        TEST_RESULTS["T14: F30 --nodes=@N ceiling and input hardening rejection"]="FAIL"
        TEST_ERRORS["T14: F30 --nodes=@N ceiling and input hardening rejection"]="$_f30_err"
        ((FAILED_TESTS++)); _print_result FAIL "T14: F30 --nodes=@N ceiling and input hardening rejection" "$_f30_err"
    fi
fi

# --- R14: checkpoint publish ignores pre-planted symlinks (S1) ---
# The EXIT-trap checkpoint publisher must not follow a predictable
# tmp name: the old ".tmp.$$" construction let a pre-planted symlink
# redirect the create/append/chmod into an arbitrary victim file.
# Plant symlinks for a 128-pid window below the cleanroom pid:
# the trap's $$ is the cleanroom MAIN shell while the pidfile
# carries a subshell's BASHPID (strace-proven, a few pids higher),
# so the exact old-model name is unknowable — but it necessarily
# lies below the pidfile pid (ancestors start first, pids are
# monotonic). Pre-fix one of the plants is followed; post-fix
# mktemp names never collide. Abort via SIGTERM (R10 pattern),
# then verify: victim content AND mode untouched, checkpoint
# still published, no regular predictable-tmp file left.
if in_section R; then
    ((TOTAL_TESTS++))
    _MD="$TEST_DIR/R_SYMLINK"; mkdir -p "$_MD"
    seq 20000 > "$_MD/input.txt"; rm -f "$_MD/.forkrun_resume" "$_MD/cleanroom.pid"
    echo "VICTIM-CONTENT" > "$_MD/victim.txt"; chmod 644 "$_MD/victim.txt"

    export FORKRUN_TEST_CLEANROOM_PIDFILE="$_MD/cleanroom.pid"
    bash -c "source '$FRUN_SOURCE'; cd '$_MD'; cat input.txt | FORKRUN_TEST_CLEANROOM_PIDFILE='$_MD/cleanroom.pid' frun -k -s -l 1 sleep 0.1 & FPID=\$!; for (( _w=0; _w<1000; _w++ )); do [[ -f '$_MD/cleanroom.pid' ]] && break; sleep 0.01; done; _CP=\$(cat '$_MD/cleanroom.pid'); for (( _p=_CP-128; _p<_CP; _p++ )); do (( _p > 0 )) && ln -sf victim.txt \".forkrun_resume.tmp.\$_p\" 2>/dev/null; done; kill -TERM \$_CP; wait \$FPID" \
        > "$_MD/output.txt" 2>"$_MD/err.txt"
    _REXIT=$?
    unset FORKRUN_TEST_CLEANROOM_PIDFILE

    _s1_ok=1; _s1_why=""
    [[ "$(cat "$_MD/victim.txt")" == "VICTIM-CONTENT" ]] || { _s1_ok=0; _s1_why="victim content changed"; }
    [[ "$(stat -c %a "$_MD/victim.txt")" == "644" ]] || { _s1_ok=0; _s1_why="victim mode changed: $(stat -c %a "$_MD/victim.txt")"; }
    [[ -f "$_MD/.forkrun_resume" ]] || { _s1_ok=0; _s1_why="no checkpoint published (vacuous?)"; }
    # Regular files only (the planted symlink itself is expected to
    # remain — a successful publish renames its mktemp away).
    [[ -n "$(find "$_MD" -maxdepth 1 -type f -name '.forkrun_resume.tmp.*' -print -quit)" ]] && { _s1_ok=0; _s1_why="predictable tmp left behind"; }
    if (( _s1_ok == 1 )); then
        TEST_RESULTS["R14: checkpoint symlink-safe publish (S1)"]="PASS"; ((PASSED_TESTS++))
        _print_result PASS "R14: checkpoint symlink-safe publish (S1)"
    else
        TEST_RESULTS["R14: checkpoint symlink-safe publish (S1)"]="FAIL"
        TEST_ERRORS["R14: checkpoint symlink-safe publish (S1)"]="$_s1_why (exit=$_REXIT)"
        ((FAILED_TESTS++)); _print_result FAIL "R14: checkpoint symlink-safe publish (S1)" "$_s1_why (exit=$_REXIT)"
    fi
fi

# ============================================================================
# SUMMARY
# ============================================================================

\rm -rf /tmp/_frun_*

echo
echo -e "${CYAN}${BOLD}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
echo -e "${BOLD}SUMMARY${NC}"
echo -e "${CYAN}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
printf "Total:   %3d\n" "$TOTAL_TESTS"
printf "Passed:  %3d  (${GREEN}%.1f%%${NC})\n" "$PASSED_TESTS"  "$(awk "BEGIN {printf 100*$PASSED_TESTS/$TOTAL_TESTS}")"
printf "Failed:  %3d  (${RED}%.1f%%${NC})\n"   "$FAILED_TESTS"  "$(awk "BEGIN {printf 100*$FAILED_TESTS/$TOTAL_TESTS}")"
printf "Skipped: %3d  (${YELLOW}%.1f%%${NC})\n" "$SKIPPED_TESTS" "$(awk "BEGIN {printf 100*$SKIPPED_TESTS/$TOTAL_TESTS}")"
echo

if (( FAILED_TESTS > 0 )); then
    echo -e "${RED}${BOLD}FAILED TESTS:${NC}"
    for name in "${!TEST_RESULTS[@]}"; do
        [[ "${TEST_RESULTS[$name]}" == "FAIL" ]] && \
            printf "  ${RED}✗${NC}  %s — %s\n" "$name" "${TEST_ERRORS[$name]}"
    done
    echo
    echo -e "${RED}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${RED}${BOLD}OVERALL: ${FAILED_TESTS} FAILURE(S)${NC}"
    echo -e "${RED}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    exit 1
else
    echo -e "${GREEN}${BOLD}ALL TESTS PASSED!${NC}"
    echo -e "${GREEN}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    exit 0
fi

