#!/usr/bin/bash

# W-REL5-A3: record source-time extglob state under a name frun()
# does not shadow (its local extglob_was_set records entry state).
# frun() restores this source-time state on RETURN so sourcing the
# library never permanently mutates caller shell options.
if shopt -q extglob; then
   _FORKRUN_SRC_EXTGLOB_WAS_SET=true;
else
   shopt -s extglob;
   _FORKRUN_SRC_EXTGLOB_WAS_SET=false;
fi

frun() {
## bash orchestrator function for forkrun, providing extremely fast shell streaming parallelization
# USAGE:  . frun.bash && printf '%s\n' "${args[@]}" | frun [-flags] [--] parFunc ["${args0[@]}"]
# FLAGS:  [-j <W>] [-l <L>][-b <bytes>] [-k|-u] [-s|-U] [-i|-I] [-d <char>] [-E] [-v] [-h]
#  HELP:  . frun.bash && frun --help

    # W-REL3/R19: normalize caller IFS. Unquoted expansions below
    # (e.g. ${FORKRUN_EXTRA_FUNCS} at wrapper-build time) mis-split
    # under a hostile/inherited IFS=: (zero output, exit 0). Save,
    # normalize to default, restore on every return via RETURN trap
    # (separate from the EXIT trap installed later; exec wipes traps
    # anyway). Unset-IFS callers restore as default-set, which
    # splits identically.
    local _fr_saved_ifs="${IFS-$' \t\n'}"
    # W-REL5-A5: scoped nounset guard. frun indexes caller positionals
    # that are unbound under set -u, so relax for the call and restore
    # on RETURN alongside the IFS and extglob restores.
    local _fr_saved_u=$-
    set +u
    IFS=$' \t\n'
    # W-REL5-A3: the RETURN trap also restores the SOURCE-time extglob
    # state, so one frun invocation undoes the shopt -s extglob that
    # sourcing performed. Nested frun calls run in pipeline subshells
    # or fresh exec-ed shells, so the restore cannot leak outward.
    # W-REL6-1.4: restore-and-untrap. The trap used to persist in the
    # caller after frun returned; its body reads frun-locals that no
    # longer exist, so the next sourced library died under set -u
    # (_fr_saved_ifs: unbound variable). The trap fires once, on
    # frun() return itself (verified: nested helper returns do not
    # fire it), so removing it here is exactly "on frun exit". The
    # FUNCNAME guard keeps the restore unconditional (today's
    # semantics) while the untrap happens only for frun's own return.
    trap 'IFS="$_fr_saved_ifs"; if [[ "${_fr_saved_u}" == *u* ]]; then set -u; else set +u; fi; ${_FORKRUN_SRC_EXTGLOB_WAS_SET:-true} || shopt -u extglob; [[ "${FUNCNAME[0]:-}" == "frun" ]] && trap - RETURN' RETURN

    # --- MULTI-INPUT PARAMETER SWEEP (::: / ::::) INTERCEPT ---
    local _fr_has_sweep=false
    local -a _FR_SWEEP_ORIG=()
    local _skip_next=false
    local _fr_a

    for _fr_a in "$@"; do
        if $_skip_next; then _skip_next=false; continue; fi
        if [[ "$_fr_a" == "--resume" || "$_fr_a" == "--checkpoint-file" ]]; then
            _skip_next=true; continue
        fi
        _FR_SWEEP_ORIG+=("$_fr_a")
        if [[ "$_fr_a" == ":::" || "$_fr_a" == "::::" ]]; then
            _fr_has_sweep=true
        fi
    done

    if $_fr_has_sweep; then
        local -a _fr_base_args=()
        local -a _fr_cur_list=()
        local -a _fr_A_dims=()
        local _fr_dim=0
        local _fr_mode=""
        local _fr_delim=$'\n'
        local _fr_link=false
        local _fr_prev=""

        for _fr_a in "$@"; do
            if [[ "$_fr_a" == ":::" || "$_fr_a" == "::::" ]]; then
                if [[ -n "$_fr_mode" ]]; then
                    eval "_fr_A${_fr_dim}=(\"\${_fr_cur_list[@]}\")"
                    _fr_A_dims+=("_fr_A${_fr_dim}")
                    ((_fr_dim++))
                fi
                _fr_mode="$_fr_a"
                _fr_cur_list=()
                continue
            fi

            if [[ -z "$_fr_mode" ]]; then
                if [[ "$_fr_a" == "--link" ]]; then
                    _fr_link=true
                    continue
                fi

                if [[ "$_fr_prev" == "-d" || "$_fr_prev" == "--delim" || "$_fr_prev" == "--delimiter" ]]; then
                    _fr_delim="${_fr_a:0:1}"
                    _fr_prev=""
                elif [[ "$_fr_a" == --delim=* ]]; then
                    _fr_delim="${_fr_a#*=}"
                    _fr_delim="${_fr_delim:0:1}"
                elif [[ "$_fr_a" == -d?* ]]; then
                    _fr_delim="${_fr_a:2:1}"
                elif [[ "$_fr_a" == "-z" || "$_fr_a" == "--null" ]]; then
                    _fr_delim=""
                else
                    _fr_prev="$_fr_a"
                fi
                _fr_base_args+=("$_fr_a")
            elif [[ "$_fr_mode" == ":::" ]]; then
                _fr_cur_list+=("$_fr_a")
            elif [[ "$_fr_mode" == "::::" ]]; then
                local -a _tmp_map=()
                if [[ "$_fr_a" == "-" ]]; then
                    if [[ -z "$_fr_delim" ]]; then mapfile -d '' -t _tmp_map < /dev/stdin; else mapfile -d "$_fr_delim" -t _tmp_map < /dev/stdin; fi
                else
                    if [[ -z "$_fr_delim" ]]; then mapfile -d '' -t _tmp_map < "$_fr_a"; else mapfile -d "$_fr_delim" -t _tmp_map < "$_fr_a"; fi
                fi
                _fr_cur_list+=("${_tmp_map[@]}")
            fi
        done
        if [[ -n "$_fr_mode" ]]; then
            eval "_fr_A${_fr_dim}=(\"\${_fr_cur_list[@]}\")"
            _fr_A_dims+=("_fr_A${_fr_dim}")
        fi

        local _fr_eval_str=""
        local _fr_i

        local _fr_fmt=""
        for _fr_i in "${!_fr_A_dims[@]}"; do _fr_fmt+="%q "; done
        _fr_fmt="${_fr_fmt% }\\0"

        if $_fr_link; then
            local _fr_min_len=-1
            local _fr_max_len=-1
            for _fr_i in "${!_fr_A_dims[@]}"; do
                local _len; eval "_len=\${#_fr_A${_fr_i}[@]}"
                if (( _fr_min_len == -1 || _len < _fr_min_len )); then _fr_min_len=$_len; fi
                if (( _len > _fr_max_len )); then _fr_max_len=$_len; fi
            done
            if (( _fr_min_len == -1 )); then _fr_min_len=0; fi

            if (( _fr_min_len != _fr_max_len && _fr_min_len > 0 )); then
                echo "forkrun [WARNING]: --link zip-mode lists have different lengths. Truncating combinations to the shortest length ($_fr_min_len)." >&2
            fi

            _fr_eval_str+="for (( _fr_idx=0; _fr_idx<${_fr_min_len}; _fr_idx++ )); do"$'\n'
            _fr_eval_str+="  printf '$_fr_fmt' "
            for _fr_i in "${!_fr_A_dims[@]}"; do _fr_eval_str+="\"\${_fr_A${_fr_i}[_fr_idx]}\" "; done
            _fr_eval_str+=$'\n'"done"$'\n'
        else
            for _fr_i in "${!_fr_A_dims[@]}"; do _fr_eval_str+="for a${_fr_i} in \"\${_fr_A${_fr_i}[@]}\"; do"$'\n'; done
            _fr_eval_str+="printf '$_fr_fmt' "
            for _fr_i in "${!_fr_A_dims[@]}"; do _fr_eval_str+="\"\$a${_fr_i}\" "; done
            _fr_eval_str+=$'\n'
            for _fr_i in "${!_fr_A_dims[@]}"; do _fr_eval_str+="done"$'\n'; done
        fi

        local sweep_export=""
        [[ -z "${_FR_IN_CLEANROOM:-}" ]] && sweep_export="FORKRUN_SWEEP_ARGS=\"\$(declare -p _FR_SWEEP_ORIG 2>/dev/null)\""

        if [[ -n "${_FR_IN_CLEANROOM:-}" ]]; then
            eval "$_fr_eval_str" | eval "$sweep_export frun __exec__ -z --_sweep \"\${_fr_base_args[@]}\""
        else
            eval "$_fr_eval_str" | eval "$sweep_export frun -z --_sweep \"\${_fr_base_args[@]}\""
        fi
        return $?
    fi

(
    # 1. WRAPPER LOGIC (Current Shell)
    [[ "${1}" == '__exec__' ]] || {

        # W-REL5-A3: undo the source-time shopt -s extglob in THIS
        # shell before exec replaces it. The cleanroom enables its
        # own extglob, and nested frun calls run in subshells, so
        # this restore cannot leak inward. The RETURN trap repeats
        # it for paths that return instead of exec.
        ${_FORKRUN_SRC_EXTGLOB_WAS_SET:-true} || shopt -u extglob

        # Check if already setup (and FD is valid), otherwise bootstrap
        { ${FORKRUN_RING_ENABLED:-false} && (( ${FORKRUN_MEMFD_LOADABLES:-0} > 0 )); } || _forkrun_bootstrap_setup --fast

        # Generate list of loadables to enable in the new shell
        (( ${#ring_funcs[@]} > 0 )) || ring_list 'ring_funcs'
        printf -v ring_enable '%s ' "${ring_funcs[@]}"

        for nn in "${@##\-*}"; do
            [[ ${nn} ]] && declare -F -- "$nn" &>/dev/null && ! [[ " ${FORKRUN_EXTRA_FUNCS} " == *" ${nn} "* ]] && FORKRUN_EXTRA_FUNCS+=" ${nn}"
        done
        FORKRUN_EXTRA_VARS+=" FORKRUN_EXTRA_VARS ${FORKRUN_EXTRA_FUNCS:+FORKRUN_EXTRA_FUNCS} ${FORKRUN_EXTRA_SETUP:+FORKRUN_EXTRA_SETUP} ${FORKRUN_RETRY_LIMIT:+FORKRUN_RETRY_LIMIT} ${FORKRUN_PREEMPT_MODE:+FORKRUN_PREEMPT_MODE} ${FORKRUN_SWEEP_ARGS:+FORKRUN_SWEEP_ARGS} ${FORKRUN_TRUST_RESUME:+FORKRUN_TRUST_RESUME} ${FORKRUN_DEBUG:+FORKRUN_DEBUG} ${FORKRUN_TEST_FALLOW_PIDFILE:+FORKRUN_TEST_FALLOW_PIDFILE} ${FORKRUN_TEST_INDEXER_PIDFILE:+FORKRUN_TEST_INDEXER_PIDFILE} ${FORKRUN_TEST_INGEST_PIDFILE:+FORKRUN_TEST_INGEST_PIDFILE} ${FORKRUN_TEST_DPL_FRONTIER_OUTFILE:+FORKRUN_TEST_DPL_FRONTIER_OUTFILE} ${FORKRUN_TEST_DPL_CLASSIFY_TRACE:+FORKRUN_TEST_DPL_CLASSIFY_TRACE} ${FORKRUN_TEST_CLEANROOM_PIDFILE:+FORKRUN_TEST_CLEANROOM_PIDFILE} ${FORKRUN_C_STDIN:+FORKRUN_C_STDIN} ${FORKRUN_NUMA_INGEST:+FORKRUN_NUMA_INGEST} ${FORKRUN_NUMA_INGEST_NODES:+FORKRUN_NUMA_INGEST_NODES} ${FORKRUN_NUMA_INGEST_CLAIM:+FORKRUN_NUMA_INGEST_CLAIM} ${FORKRUN_NUMA_INGEST_REPORT:+FORKRUN_NUMA_INGEST_REPORT} ${FORKRUN_NUMA_BLIND:+FORKRUN_NUMA_BLIND} ${FORKRUN_NUMA_INGEST_ZC:+FORKRUN_NUMA_INGEST_ZC} "


        local FORKRUN_FRUN_SRC="ulimit -n $(ulimit -Hn)"$'\n'
        FORKRUN_FRUN_SRC+=$'\n'"$(declare -f -- frun ${FORKRUN_EXTRA_FUNCS:-} 2>/dev/null; declare -p -- ${FORKRUN_EXTRA_VARS} 2>/dev/null)"
        [[ -n "${FORKRUN_EXTRA_SETUP}" ]] && FORKRUN_FRUN_SRC+=$'\n'"${FORKRUN_EXTRA_SETUP}"

        # EXEC into Clean Room
        # /proc/self/fd/ is safer than $BASHPID in some namespace contexts
        exec -c "${BASH:-bash}" --norc --noprofile -c 'enable -f "/proc/self/fd/'"${FORKRUN_MEMFD_LOADABLES}"'" '"${ring_enable}"' ring_list
export LC_ALL=C
export _FR_IN_CLEANROOM=1
set +m
shopt -s extglob
'"${FORKRUN_FRUN_SRC}"'
frun __exec__ "$@"
' -- "${@}" 0<&${fd00} 1>&${fd11} 2>&${fd22}

        # (Exec replaces process, so we never reach here)
    }
    # 2. WORKER LOGIC (Clean Shell)
    shift 1 # Remove __exec__

    if [[ -n "${FORKRUN_SWEEP_ARGS:-}" ]]; then
        eval "FORKRUN_ORIG_ARGS=${FORKRUN_SWEEP_ARGS#*=}"
        FORKRUN_EXTRA_VARS="${FORKRUN_EXTRA_VARS// FORKRUN_SWEEP_ARGS /}"
    else
        FORKRUN_ORIG_ARGS=("$@")
    fi

    # W-REL6-1.3: pre-render the %q-quoted entry argv for the crash-message
    # resume hint. Built here under normal quoting rules so the
    # single-quoted EXIT trap below only interpolates, never quotes or
    # loops. Nested frun calls (sweep restart) rebuild it on entry,
    # matching the trap-time ORIG_ARGS read it replaces.
    FORKRUN_RESUME_CMDLINE=""
    for _fr_hint_arg in ${FORKRUN_ORIG_ARGS[@]+"${FORKRUN_ORIG_ARGS[@]}"}; do
        FORKRUN_RESUME_CMDLINE+=" $(printf '%q' "$_fr_hint_arg")"
    done

    # # # # # SETUP # # # # #
    local cmdline_str ring_ack_str done_str delimiter_val pCode extglob_was_set worker_func_src nn N nWorkers0 arg fd0 fd1 fd2 numa_map_str parsed_numa_nodes_arg have_taskset_flag last_conflict numa_map_str exact_lines_val array_var resume_file order_mode unsafe_flag stdin_flag byte_mode_flag dry_run_flag checkpoint_file safe_checkpoint_file prefer_external_flag NORMAL_EXIT_FLAG c_plugin_arg tui_flag TUI_PID preempt_mode is_sweep status trap_status
    local -g fd_spawn_r fd_spawn_w fd_fallow_r fd_fallow_w fd_order_r fd_order_w ingress_memfd fd_write fd_scan nWorkers nWorkersMax
    local -gx LC_ALL
    local -a fallow_args
    local -ga fd_out P order_args ring_init_opts

    LC_ALL=C
    set +m

    if shopt -q extglob; then
        extglob_was_set=true;
    else
        shopt -s extglob;
        extglob_was_set=false;
    fi

    # --- PREEMPTION & CHECKPOINT DETECTION ---
    preempt_mode="${FORKRUN_PREEMPT_MODE:-auto}"
    if [[ "$preempt_mode" == "auto" ]]; then
        if [[ -n "${SLURM_JOB_ID:-}" ]]; then
            preempt_mode=1
        else
            preempt_mode=0
        fi
    fi

    # --- HELPER: Expand units (IEC/IEEE prefixes) ---
    _expand_unit() {
        local val iec num p
        val="${1,,}"
        iec=false
        # W-REL5-A10: fail-closed validation. Anything that is not a
        # plain integer with an optional single unit suffix is refused
        # with a clear error instead of being silently misparsed
        # (1.5G truncated to 1, -5M clamped to INT64_MAX, 1e3 exponent
        # form clamped, 0x10 read as octal 8, 1_000 mangled). Empty
        # stays empty-ok for open ranges; 0 stays 0.
        # Engine-defined sentinels (apply_config: "0"->default max,
        # "-1"->maximum max; "-0"/"+0"->min/max slots) pass through
        # verbatim -- they are not integers to expand. Every other
        # negative stays refused.
        if [[ -z "$val" ]]; then REPLY=""; return 0; fi
        [[ "$val" == "0" ]] && { REPLY=0; return 0; }
        [[ "$val" == "-1" ]] && { REPLY=-1; return 0; }
        [[ "$val" == "-0" ]] && { REPLY=-0; return 0; }
        [[ "$val" == "+0" ]] && { REPLY=+0; return 0; }
        [[ "$val" =~ ^\+?[0-9]+(([kmgtpe]i?)?b?)?$ ]] || {
            printf 'forkrun [ERROR]: invalid size or count value %q (want <integer>[k|m|g|t|p|e][i][B], e.g. 100, 1k, 2MiB).\n' "$1" >&2
            return 1
        }
        [[ "${val}" == +* ]] && { iec=true; val="${val#+}"; }
        num="${val//[^0-9]/}"
        [[ $num ]] || if [[ ${val} ]]; then return 1; else REPLY=''; return 0; fi
        # W-REL6-1.2: fail closed on leading zeros. Every consumer parses
        # with bash (( )), which reads a leading 0 as OCTAL: -j 00 used to
        # silently drop every record (rc 0), -j 08 aborted mid-pipeline
        # with a checkpoint claiming "truncate to 0 bytes". A multi-digit
        # digit-run starting with 0 is refused outright here — catching
        # the class, not the instances. Single "0" and the engine
        # sentinels pass through above; unit-suffixed forms share this
        # same num check.
        if [[ "${#num}" -gt 1 && "$num" == 0* ]]; then
            local _lz_stripped="${num#"${num%%[!0]*}"}"
            [[ -z "$_lz_stripped" ]] && _lz_stripped=0
            printf 'forkrun [ERROR]: invalid size or count value %q: leading zeros are refused (bash would parse them as octal; write %s instead).\n' "$1" "$_lz_stripped" >&2
            return 1
        fi
        { [[ "${num}" == "${val}" ]] || [[ -z ${num} ]]; } && { REPLY="${num}"; return 0; }
        [[ "${val}" == *i* ]] && iec=true
        p=0
        case "${val}" in
            *k*) p=1 ;; *m*) p=2 ;; *g*) p=3 ;; *t*) p=4 ;; *p*) p=5 ;; *e*) p=6 ;;
        esac
        if ${iec}; then REPLY="${val[0]//[^-]/}$(( num << (10 * p) ))"; else REPLY="${val[0]//[^-]/}$(( num * (1000 ** p) ))"; fi
        (( REPLY < -1 )) && { REPLY=$(( (1<<63) - 1 )); printf '\nWARNING: value expanded to larger than maximum int64. truncated to %s \n' "$REPLY" >&2; }
        return 0
    }

    # --- HELPER: Parse Ranges (N, N:M, :M, N:) ---
    _parse_count() {
        local type val v1 v2
        case "$1" in
            lines|bytes|workers)  type="$1"  ;;
            *)  return 1  ;;
        esac
        val="$2"
        if [[ "$val" == *:* ]]; then
            v1="${val%:*}"; v2="${val#*:}"

            # W-REL5-A10: propagate _expand_unit refusal instead of
            # running on with a stale REPLY.
            _expand_unit "$v1" || { echo "forkrun [ERROR]: Invalid ${type} range bound: '$v1'" >&2; NORMAL_EXIT_FLAG=true; return 1; }
            ring_init_opts+=("--${type}0=${REPLY}");
            [[ $REPLY ]] && case "${type}" in
                lines)    byte_mode_flag=false   ;;
                bytes)    byte_mode_flag=true    ;;
            esac

            _expand_unit "$v2" || { echo "forkrun [ERROR]: Invalid ${type} range bound: '$v2'" >&2; NORMAL_EXIT_FLAG=true; return 1; }
            ring_init_opts+=("--${type}-max=${REPLY}")
            [[ $REPLY ]] && case "${type}" in
                workers)  nWorkersMax="${REPLY}" ;;
                lines)    byte_mode_flag=false   ;;
            esac
         else
            _expand_unit "$val" || { echo "forkrun [ERROR]: Invalid ${type} value: '$val'" >&2; NORMAL_EXIT_FLAG=true; return 1; }
            ring_init_opts+=("--${type}=${REPLY}")
            case "${type}" in
                workers)  [[ $REPLY ]] && nWorkersMax="${REPLY}" ;;
                lines)    byte_mode_flag=false   ;;
                bytes)    byte_mode_flag=true    ;;
            esac
         fi
        return 0
    }

    # --- HELPER: Display HELP ---
    _frun_displayHelp() {
        case "$1" in
            --usage|--help=usage)
                cat <<'EOF' >&2

USAGE: . frun.bash && printf '%s\n' "${args[@]}" | frun [-flags] [--] parFunc ["${args0[@]}"]
FLAGS: [-j <W>] [-l <L>][-b <bytes>] [-k|-u] [-s|-U] [-i|-I] [-d <char>] [-E] [-v] [-h]
HELP:  . frun.bash && frun --help

EOF
                ;;
            *)
                _frun_displayHelp "--usage"
                cat <<'EOF' >&2

# # # # # FORKRUN V3 FLAGS # # # # #

### DATA PASSING & DELIMITERS
  <default>             : Pass arguments fully quoted via cmdline ("${A[@]}"). (no flag needed)
  -U, --unsafe          : Pass arguments unquoted via cmdline (${A[*]}). (WARNING: This flag forces Bash AST array expansion. Do NOT use this flag to speed up external binaries, as it disables the ultra-fast C-level vfork engine!)
  -s, --stdin           : Pass data to the worker via its stdin (instead of via cmdline arguments).
                          NOTE (DPL regular files): DPL ingest resets the input fd to byte 0 at entry (INVARIANTS S16 -- the coordinate base is always 0, enforced by reset, never by trusting the inherited offset). The fd is a shared open-file description: `{ read hdr; frun; } < file` reads the header in the shell, then frun ingests from byte 0. The fd's final position after the run depends on the transfer mode (serialized read leaves it at EOF; zero-copy/pread leave it at 0).
  -b, --bytes <N>       : Byte mode. Split the stream into N-byte chunks instead of using delimiters (implies -s). Supports standard prefixes (e.g., -b 1M).
  -z, --null            : Use NULL (\0) as the record delimiter instead of newline.
  -d, --delim <char>    : Use a custom single-character record delimiter.

### EXECUTION BACKENDS
  -X, --external        : Force external binary execution to enable the ultra-fast C-level vfork engine, which is FASTER than parallelizing the equivalent builtin command. If a command exists as both a builtin and a disk binary, this prefers the disk binary. (NOTE: If -U or -i are used, the ultra-fast-path is disabled, and this flag has no effect; -I stays on the fast path).
  -C, --plugin <so:fn>    : Load a native C plugin for zero-tax execution. Format: `-C path/to/plugin.so:function_name`. If a .c file exists alongside the .so, it will be auto-compiled with `gcc -O3 -shared -fPIC`. With `-C`, `-s`/`-b` select stdin delivery (the plugin reads its batch from fd 0 until EOF); a plugin declaring FLAG_RAW receives the raw window instead. See DOCS/C_PLUGIN.md for additional info.

### OUTPUT MODES
  --buffered            : (DEFAULT) Buffered / "atomic fan-in" mode. Output is stored in a memfd and printed once the whole batch finishes.
  -k, --ordered         : Ordered mode. Same as buffered, but output is printed strictly in input-batch order.
  -u, --realtime        : Unbuffered/realtime mode. **WARNING: AVOID UNLESS ABSOLUTELY NECESSARY.** Workers write directly to STDOUT yields ~0 performance gain over `--buffered`, but risks severe I/O slowdowns, hopelessly scrambled output (byte-level interleaving), and duplicate lines on crash recovery. Use *only* for commands with guaranteed atomic writes where immediate terminal feedback is mandatory.
  -o, --order <mode>    : Explicitly set the mode (buffered, ordered, realtime).

### WORKER & BATCH SCALING (Dynamic Ranges)
  *Syntax note: Options accepting <init>:<max> allow you to define the starting value and the upper bound for the dynamic PID controller. Setting <init> and <max> to 0 or -1 has special meaning. Examples: 1:0 (DEFAULT) (start at 1, scale to default max) | 0:-1 (start at default max, scale to maximum allowed) | 4:16 (start at 4, scale to max of 16).*

  -j, -P, --workers <W> : Set the number of concurrent workers. Supports <init>:<max> (e.g., -j 4:32). Default max is the number of logical cores.
  -l, --lines <L>       : Set the batch size (lines per worker). Supports <init>:<max> (e.g., -l 10:10000). Default max is 4096.
  -L, --exact-lines <N> : Force exactly N lines per batch. NUMA-native since v3.5.0 (scanning is serialized across nodes and a batch may straddle a NUMA chunk boundary — prefer -l unless exact counts are required).
  -t, --timeout <us>    : Set the maximum wait time (in microseconds) for a partial batch before flushing early.

### STRING SUBSTITUTION
  -i, --insert          : Replace {} in the command string with the inputs passed on stdin.
  -I, --insert-id       : Replace {ID} in the command string with [{NODE_NUM}.]{WORKER_NUM}.{BATCH_NUM}. {ID} is unique per batch, and can be used to redirect output per batch.

### LIMITS & TOPOLOGY
  -n, --limit <N>       : Stop processing after exactly N records have been claimed.
  --nodes, --numa <map> : Control NUMA topology mapping. Nodes that do not exist will be skipped (excluding for @N).
  --dpl-numa-blind      : DPL only (FORKRUN_NUMA_INGEST=distributed-pwrite-lazy): run the distributed ingest with NO enforced NUMA placement (no executor affinity/mempolicy, no scanner/indexer/worker pinning). Shard architecture unchanged; attestation mode 2. Control mode for isolating distributed-scheduling vs locality benefits.
  --dpl-zero-copy       : DPL only: transfer regular-file chunks with copy_file_range (fallback: double-splice, then read/write) instead of read+pwrite staging. Parallel reads across executors. Report field "transfer" attests the rung used.
  --dpl-pread           : DPL only (regular files): parallel explicit-offset pread transfer (no copy_file_range/splice rungs; attested zero_copy=2). Rejected at DPL entry for pipe input. Mutually exclusive with --dpl-zero-copy.
                          auto (default): Autodetect all physical online nodes.
                          @N: Oversubscribe / force N logical nodes.
                          0,1: Explicitly bind to physical NUMA nodes 0 and 1.
                          0:3: Explicitly bind to physical NUMA nodes 0 and 1 and 2 and 3.
  --halt <val>          : Halt the pipeline if too many batches fail. Format: fail=N or fail=N% (e.g., --halt fail=10%).
  -N, --dry-run         : Dry run. Print the generated command strings instead of executing them.
  -v, --verbose         : Increase verbosity (prints the worker-spawn summary, plugin-compile notes, and NUMA stats to stderr). Implies --stats.
  +v, --no-verbose      : Decrease verbosity. Disables --stats.
  -V, --version         : Prints forkrun version number
  --stats               : Prints NUMA statistics to stderr (currently ignored for UMA)
  --tui, --progress     : Opens a Live Telemetry Dashboard visualizing the internal stream and buffers

### MULTI-INPUT PARAMETER SWEEPS
  ::: <args>            : Treat subsequent arguments as inputs. Generates Cartesian cross-product if multiple ::: are used.
  :::: <files>          : Treat subsequent arguments as files and read inputs from them (use - for stdin).
  --link                : Zip parameter lists together instead of generating a full cross-product.
  *Note*: When using sweeps, parameters are automatically unpacked and passed as positional arguments ($1, $2, etc.) to
          your function, or you can use {1}, {2}, etc. to insert them explicitly into your command string.

### ERROR HANDLING & RETRIES
  -E, --retry-nonzero-exit    : Activate auto-retry machinery for commands returning non-zero exit codes. When active, `|| exit $?` is appended to the parallelized command, meaning any non-zero return triggers a worker kill and batch retry.
  *Note on subshells*: When parallelizing functions that spawn subshells without -E active,
  failures must be manually guarded to return 200 to trigger the retry machinery (along with
  137 SIGKILL and 139 SIGSEGV). To protect the entire subshell, use the following pattern:
      ff() {
        # ...
        (
          # all subshell cmds
          true   # <--- ADD THIS AT THE VERY END OF THE SUBSHELL
        ) || return 200
        # ...
      }

### CHECKPOINT & RESUME
  --resume <file>       : Resume a previously aborted pipeline using the specified checkpoint file.
                          - Buffered/Ordered modes: Provides "Exactly-Once" semantics. Ensure you truncate your output file to the byte count specified in the crash message before resuming.
                          - Realtime (-u) mode: Provides "At-Least-Once" semantics. Resuming may result in a few duplicate lines at the failure boundary.
  --checkpoint-file <f> : Specify a custom filename for the checkpoint file written on failure. (Default: .forkrun_resume)

### UNSETTING FLAGS
  +U, +s, +N, +i, +I, +E, +X, +v, --no-stats : disables the corresponding flag listed above, restoring default behavior. If both +flag and -flag are used, the last one passed wins.

### PERFORMANCE TIP: TRANSPARENT HUGE PAGES
  forkrun's internal shared ring-state mapping is `madvise(MADV_HUGEPAGE)`-hinted automatically, so it can use Shmem Transparent Huge Pages whenever `/sys/kernel/mm/transparent_hugepage/shmem_enabled` is 'advise' or 'always'.
  A much larger effect (50-60% higher top-end throughput in `-s`/`-b`/`-C` modes, plus a large reduction in system time, especially in `-C` mode) comes from THP being used for the memfd-backed input/output data itself. That data is only ever accessed via read/write/copy_file_range/sendfile, never mmap, so it is NOT covered by 'advise' mode (which requires an actual madvise-hinted mapping over the data to take effect) -- 'always' is currently required to get this gain, since it is a pure inode/size-based policy that applies regardless of how the file is accessed:
      `echo always | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled`
  If you'd rather not change this system-wide, 'advise' is a safe, more conservative default that still helps the ring-state mapping:
      `echo advise | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled`
  If shmem_enabled is set to 'never', forkrun will print a one-time recommendation to stderr on startup. (Note: hugetlbfs-backed hugepages are NOT supported and are not the same thing as this setting -- forkrun relies solely on THP, not HUGETLB.)

### ENVIRONMENT VARS
  FORKRUN_RETRY_LIMIT   : Controls how many times a batch will be retried before it is declared poisoned. 0 means declared poisoned after the 1st failure. A negative value means it will never be declared poisoned (and could retry indefinitely). Default is 3.
  FORKRUN_EXTRA_FUNCS   : Use this to specify required sub-functions to pass into frun's environment.
      EXAMPLE: `hh() { echo "$@"; }; gg() { hh "$@"; }; ff() { gg "$@"; };`. If you call `frun ff <inputs` the definition for `ff` will automatically be available to `frun` but the definitions for `gg` and `hh` will not be. Instead, call `FORKRUN_EXTRA_FUNCS='gg hh' frun ff <inputs`.
  FORKRUN_EXTRA_VARS    : Use this to specify (environment) variables to pass into frun's environment. NOTE: `FORKRUN_EXTRA_VARS='PATH [...]'` is required to propagate a custom PATH into frun's environment.
      EXAMPLE: If your code depends on variable X and X is only defined in your current shell session (and not in the code you are running) then you need to call `frun` via `FORKRUN_EXTRA_VARS='X' frun ...`
  FORKRUN_EXTRA_SETUP   : Use this to specify raw commands that need to be run in frun's environment during setup.
      EXAMPLE: If you are running frun with a custom loadable builtin, then you would enable it via `FORKRUN_EXTRA_SETUP='enable -f "/path/to/custom_loadable.so" custom_loadable'`
  FORKRUN_PREEMPT_MODE  : Controls SLURM preemption detection and handling.
      auto (default): Automatically detect SLURM environment by checking for SLURM_JOB_ID. Enables preemption traps if running under SLURM.
      0 or false: Disable preemption handling entirely.
      1 or true: Force-enable preemption handling (useful for testing or non-SLURM environments that send SIGTERM/SIGUSR1).
      When enabled, forkrun catches SIGTERM (preemption/scancel) and SIGUSR1 (SLURM --signal=B:USR1@<time>) to freeze the pipeline and generate a checkpoint for perfect resume capability.
  FORKRUN_DEBUG         : Engine diagnostics flag (read by the C substrate; forwarded into the cleanroom). Off by default.
  FORKRUN_TRUST_RESUME  : `=1` bypasses the interactive resume consent gate for unattended resumption (see --resume above). Prefer confirming.
  FORKRUN_C_STDIN       : Internal ambient mode flag for `-C` with `-s`/`-b` (plugin reads its batch from fd 0). Managed by the wrapper.
  FORKRUN_SWEEP_ARGS    : Internal sweep plumbing (serialized sweep dimensions). Managed by the wrapper.
  FORKRUN_TMPDIR        : Bootstrap override: preferred directory for the transient `.so` extraction (ahead of the XDG/runtime/shm/tmp fallbacks).
  FORKRUN_NUM_NODES     : Nodes in play, computed by the wrapper from `--nodes`/`--numa` (default 1). Read-only signal, not a knob — presetting it has no effect.
  FORKRUN_TEST_FALLOW_PIDFILE / FORKRUN_TEST_INDEXER_PIDFILE / FORKRUN_TEST_INGEST_PIDFILE / FORKRUN_TEST_CLEANROOM_PIDFILE / FORKRUN_TEST_DPL_FRONTIER_OUTFILE: Test-only hooks (pidfile targeting for signal/chaos tests; frontier outfile captures ring_dpl_frontier at ingest reap). No effect on production runs.

EOF
                ;;
        esac
    }

    # Config Vars
    order_mode='buffered'
    unsafe_flag=false
    byte_mode_flag=false
    verbose_flag=false
    stats_flag=false
    dry_run_flag=false
    is_func_flag=false
    resume_flag=false
    retry_nonzero_exit_flag=false
    prefer_external_flag=false
    tui_flag=false
    delimiter_val=$'\n'
    ring_init_opts=()
    checkpoint_file='.forkrun_resume'
    c_plugin_arg=""

    # Parse Arguments
    while true; do
        case "$1" in
            -k|--keep-order|--ordered)          order_mode='ordered'  ;;
            -u|--unbuffered|--realtime)         order_mode='realtime' ;;
            --buffered|--atomic)                order_mode='buffered' ;;

            -z|--null)                              delimiter_val=''  ;;

            -U|--unsafe|--UNSAFE)                   unsafe_flag=true  ;;
            +U|--safe|--SAFE)                       unsafe_flag=false ;;

            -s|--stdin)                              ${is_sweep:-false} || stdin_flag=true  ;;
            +s|--no-stdin)                           ${is_sweep:-false} || stdin_flag=false ;;

            -N|--dry-run|--DRY-RUN)                dry_run_flag=true  ;;
            +N|--no-dry-run|--NO-DRY-RUN)          dry_run_flag=false ;;

            -i|--insert)                       insert_args_flag=true  ;;
            +i|--no-insert)                    insert_args_flag=false ;;

            -I|--insert-id|--INSERT|--INSERT-ID) insert_id_flag=true  ;;
            +I|--no-insert-id|--NO-INSERT|--NO-INSERT-ID) insert_id_flag=false ;;

            --_sweep)                        is_sweep=true; stdin_flag=false; byte_mode_flag=false ;;

            -E|--retry-nonzero-exit)    retry_nonzero_exit_flag=true  ;;
            +E|--no-retry-nonzero-exit) retry_nonzero_exit_flag=false ;;

            -X|--external|--EXTERNAL)      prefer_external_flag=true  ;;
            +X|--no-external|--NO-EXTERNAL|--internal|--INTERNAL) prefer_external_flag=false ;;

            --tui|--TUI|--progress|--PROGRESS)                  tui_flag=true  ;;
            --no-tui|--NO-TUI|--no-progress|--NO-PROGRESS)      tui_flag=false ;;

            -C|--plugin|--PLUGIN)
                arg="${1##@(-C|--plugin|--PLUGIN)?([= $'\t'])}";
                [[ ${arg} ]] || { shift; arg="$1"; }
                [[ ${arg} ]] && c_plugin_arg="${arg}" ;;

            -v|--verbose)        verbose_flag=true;  stats_flag=true  ;;
            +v|--no-verbose)     verbose_flag=false; stats_flag=false ;;

            --stats)                                 stats_flag=true  ;;
            --no-stats)                              stats_flag=false ;;

            @(--checkpoint-file)?(?([= $'\t'])*))
                arg="${1##@(--checkpoint-file)?([= $'\t'])}";
                [[ ${arg} ]] || { shift; arg="$1"; }
                [[ ${arg} ]] && checkpoint_file="${arg}" ;;

            @(--resume)?(?([= $'\t'])*))
                arg="${1##@(--resume)?([= $'\t'])}";
                [[ ${arg} ]] || { shift; arg="$1"; }
                [[ ${arg} ]] && resume_file="${arg}"
                if [[ -f "$resume_file" ]]; then
                    local _rf_fd
                    exec {_rf_fd}<"$resume_file"
                    local _proc_rf="/proc/self/fd/$_rf_fd"

                    # 1. Parse Stream Coordinates safely line-by-line without arbitrary code execution
                    local _res_line
                    while IFS= read -r _res_line || [[ -n "$_res_line" ]]; do
                        case "$_res_line" in
                            FORKRUN_RESUME_HORIZON=+([0-9]))
                                FORKRUN_RESUME_HORIZON="${_res_line#*=}" ;;
                            FORKRUN_RESUME_STDOUT_BYTES=+([0-9]))
                                FORKRUN_RESUME_STDOUT_BYTES="${_res_line#*=}" ;;
                            FORKRUN_RESUME_JAGGED=\(*\))
                                if [[ "${_res_line#*=}" =~ ^\(\ *(\"[0-9]+:[0-9]+\"\ *)*\)$ ]]; then
                                    eval "$_res_line"
                                fi
                                ;;
                        esac
                    done < "$_proc_rf"

                    # W-REL5-A8: fail closed on ANY missing required
                    # key, naming it. A missing STDOUT_BYTES used to
                    # pass empty and resume as truncate-to-zero.
                    local _req_key
                    for _req_key in FORKRUN_RESUME_HORIZON FORKRUN_RESUME_STDOUT_BYTES; do
                        if [[ -z "${!_req_key:-}" ]]; then
                            echo "forkrun [ERROR]: Invalid or corrupt resume file '$resume_file' (missing required key ${_req_key})." >&2
                            exec {_rf_fd}<&-
                            NORMAL_EXIT_FLAG=true
                            return 1
                        fi
                    done

                    resume_flag=true

                    # NOTE: the ownership/permission gate used to live here.
                    # F29-B moved it AFTER the sandbox extraction below, so
                    # every consent prompt previews post-parse extracted
                    # values (what will RUN) instead of raw file text.

                    if (( $# == 1 )); then
                        # FULL AUTO RESUME - extract and verify execution environment
                        # NOTE: the sandbox extraction runs first so every
                        # consent prompt below previews post-parse extracted
                        # values (F29-B); the ownership gate follows it.
                        local _rf_content _vars_env _fn_env
                        _rf_content="$(< "/proc/self/fd/${_rf_fd}")"

                        local _secret_token="___FORKRUN_ENV_${BASHPID}_${RANDOM}_${RANDOM}___"
                        local _secret_end="___FORKRUN_END_${BASHPID}_${RANDOM}_${RANDOM}___"
                        local _fn_token="___FORKRUN_FN_${BASHPID}_${RANDOM}_${RANDOM}___"
                        local _fn_end="___FORKRUN_FNEND_${BASHPID}_${RANDOM}_${RANDOM}___"
                        # D10: PATH for BOTH restricted shells (the extraction
                        # sandbox and the re-render shell) points at a freshly
                        # created, then DELETED, mktemp directory. POSIX PATH
                        # search treats an empty component as CWD (F6 probe:
                        # a CWD-planted binary executed under PATH=''), so
                        # empty is not dead. A deleted directory cannot
                        # contain an executable, and its random name cannot
                        # be pre-created or guessed. The name lives in environ
                        # (not cmdline): readable at worst via /proc/self/environ,
                        # and unexploitable from inside -- rbash permits
                        # neither directory creation nor output redirection,
                        # and no builtin creates directories; live same-UID
                        # processes are outside the documented threat model.
                        # One construction, both shells: one mechanism, one probe.
                        local _epd
                        _epd="$(mktemp -d)" || {
                            echo "forkrun [ABORT]: mktemp failed constructing sandbox PATH." >&2
                            exec {_rf_fd}<&-
                            NORMAL_EXIT_FLAG=true
                            return 1
                        }
                        \rm -rf "${_epd}"
                        local parsed_env
                         parsed_env="$(env -i PATH="${_epd}" "${BASH:-bash}" --norc --noprofile --restricted -c '
                             # F29-A1: frame tokens arrive positionally ($2-$5)
                             # but are IMMEDIATELY bound to readonly names and
                             # shifted away. Hostile file content executes first
                             # (eval "$_sb" below) and could otherwise read the
                             # tokens from $2-$5 (or /proc/self/cmdline), emit
                             # a forged token-bounded frame, and `exit 0` to
                             # suppress the legitimate emission. After the
                             # shift, early-exit forgers emit token-less output
                             # the parent rejects fail-closed.
                             _sb="$1"; _tok_v="$2"; _tok_ve="$3"; _tok_f="$4"; _tok_fe="$5"
                             readonly _tok_v _tok_ve _tok_f _tok_fe
                             shift 5
                             eval "$_sb" || exit 1
                            eval "${FORKRUN_EXTRA_DEFS:-}"
                            unset FORKRUN_EXTRA_DEFS
                            trap - EXIT DEBUG RETURN ERR

                            # P2-4: newline variable that survives single-quote embedding.
                            # NOTE: $(printf "\n") strips to empty — the trailing "." prevents that.
                            _NL="$(printf "\n.")"
                            _NL="${_NL%.}"

                            # P2-1/P2-3: capture functions BEFORE wipe, verify in isolated subshell
                            _fn_text=""
                            [[ -n "${FORKRUN_EXTRA_FUNCS:-}" ]] && {
                                FORKRUN_EXTRA_FUNCS_A=(${FORKRUN_EXTRA_FUNCS})
                                _fn_text="$(builtin declare -f -- "${FORKRUN_EXTRA_FUNCS_A[@]}")"
                                [[ -n "$_fn_text" ]] && {
                                    (
                                        eval "$_fn_text" || exit 1
                                        [[ "$(builtin declare -f -- "${FORKRUN_EXTRA_FUNCS_A[@]}")" == "$_fn_text" ]] && exit 0
                                        exit 1
                                    ) || exit 1
                                }
                            }

                            # Wipe all functions so variables and emission execute function-free
                            while read -r _f; do unset -f "$_f"; done < <(compgen -A function)

                            # Render existing variables only, one declaration per line
                            _nv() { local _v; for _v in "$@"; do [[ -n "${!_v+x}" ]] && builtin declare -p -- "$_v"; done; return 0; }
                            _vars_out=""
                            _vars_out+="$(_nv FORKRUN_ORIG_ARGS FORKRUN_RETRY_LIMIT)"${_NL}
                            FORKRUN_EXTRA_VARS=" ${FORKRUN_EXTRA_VARS//[[:space:]$IFS]/ } "
                            FORKRUN_EXTRA_VARS_A=(${FORKRUN_EXTRA_VARS// FORKRUN_TRUST_RESUME /})
                            (( ${#FORKRUN_EXTRA_VARS_A[@]} > 0 )) && _vars_out+="$(_nv "${FORKRUN_EXTRA_VARS_A[@]}")"${_NL}
                            _vars_out+="$(_nv FORKRUN_EXTRA_VARS FORKRUN_EXTRA_FUNCS FORKRUN_EXTRA_SETUP)"${_NL}

                            # Round-trip verify variables in-place
                            eval "$_vars_out" || exit 1
                            _vars_check=""
                            _vars_check+="$(_nv FORKRUN_ORIG_ARGS FORKRUN_RETRY_LIMIT)"${_NL}
                            (( ${#FORKRUN_EXTRA_VARS_A[@]} > 0 )) && _vars_check+="$(_nv "${FORKRUN_EXTRA_VARS_A[@]}")"${_NL}
                            _vars_check+="$(_nv FORKRUN_EXTRA_VARS FORKRUN_EXTRA_FUNCS FORKRUN_EXTRA_SETUP)"${_NL}
                            [[ "$_vars_out" != "$_vars_check" ]] && exit 1

                            for _jp in $(jobs -p); do kill -9 "$_jp"; done
                            wait

                            # FRAME-SPLIT: variables and function text cross in
                            # SEPARATE token-bounded frames. The parent evals
                            # the vars frame immediately; the function frame is
                            # evald ONLY AFTER the layer-3 gate passes. This
                            # guarantees the gates own printf -v / declare -f
                            # previews run with NO hostile functions in scope.
                             _emit_vars="${_tok_v}${_NL}${_vars_out}${_NL}${_tok_ve}${_NL}"
                             _emit_fns="${_tok_f}${_NL}${_fn_text}${_NL}${_tok_fe}${_NL}"
                             # F29-A2: emission via EXIT trap, installed AFTER
                             # the wipe and round-trip verification above (that
                             # ordering also blocks a hostile FORKRUN_EXTRA_VARS
                             # overwrite of the emit variables). A hostile early `exit 0` fires no trap → no
                             # emission → the parent rejects fail-closed; a
                             # hostile continuation is followed by the
                             # legitimate emission, and the parent greedy
                             # ##*token parse anchors to the last
                             # (legitimate) frame. The `trap - EXIT ...`
                             # above stays the only earlier EXIT disposition.
                             # NOTE: this -c script must stay free of single
                             # quotes, trap action included: the script itself
                             # is single-quoted on the parent command line, so
                             # the first lone quote anywhere up here would end
                             # the script word early and scramble every
                             # argument after it into the sandbox positionals
                             # (silent, total emission loss; the file still
                             # parses). Double quotes only below.
                             _emit_all() { printf "%s" "${_emit_vars}${_emit_fns}"; }
                             trap _emit_all EXIT
                        ' _ "$_rf_content" "$_secret_token" "$_secret_end" "$_fn_token" "$_fn_end" 2>/dev/null)"

                        if [[ "$parsed_env" != *"${_secret_token}"* || "$parsed_env" != *"${_secret_end}"* ]]; then
                            echo "forkrun [ABORT]: Resume file environment verification failed or was intercepted." >&2
                            exec {_rf_fd}<&-
                            NORMAL_EXIT_FLAG=true
                            return 1
                        fi
                        # FRAME-SPLIT: vars frame must also be well-formed at the
                        # fn boundary; a hostile file that eats/forgets the fn
                        # tokens simply yields an empty (or failed) function
                        # frame below — fail-closed, not fail-open.
                        if [[ "$parsed_env" != *"${_fn_token}"* || "$parsed_env" != *"${_fn_end}"* ]]; then
                            echo "forkrun [ABORT]: Resume file function frame missing or intercepted." >&2
                            exec {_rf_fd}<&-
                            NORMAL_EXIT_FLAG=true
                            return 1
                        fi

                        # Extract BOTH frames.
                        _vars_env="${parsed_env##*"${_secret_token}"$'\n'}"
                        _vars_env="${_vars_env%%$'\n'"${_secret_end}"*}"
                        _fn_env="${parsed_env##*"${_fn_token}"$'\n'}"
                        _fn_env="${_fn_env%%$'\n'"${_fn_end}"*}"

                        # VARS ONLY — the parent NEVER evals the extracted frame
                        # directly (F29-A3). (3a) shape filter on the raw text,
                        # (3b) round-trip re-render inside a PATH-dead
                        # restricted shell (constructed identically to the main
                        # sandbox: one mechanism, one probe), (3c) denylist on
                        # the re-render name list. Only the re-rendered frame
                        # is eval'd below. The fn frame gets NO structural
                        # validation — function bodies are arbitrary by nature
                        # and cross only after the layer-3 gate by design.
                        # (3a) Shape filter: every non-empty line must be a
                        # declare. The double-dash form is legitimate
                        # (`declare -- FORKRUN_EXTRA_VARS=...` appears in real
                        # checkpoints) — a single-letter-only regex would
                        # break every legitimate resume carrying a plain
                        # variable. Cheap pre-filter only, not the boundary.
                        if grep -qEv '^declare -+[a-zA-Z]* |^$' <<<"$_vars_env"; then
                            echo "forkrun [ABORT]: Resume file environment verification failed or was intercepted." >&2
                            exec {_rf_fd}<&-
                            NORMAL_EXIT_FLAG=true
                            return 1
                        fi
                        # (3c) Denylist — names a forged frame must never
                        # (re)bind: the resume path's own locals (e.g.
                        # _rf_fd=1 would make the later `exec {_rf_fd}<&-`
                        # close stdout) and FORKRUN_TRUST_RESUME (the sandbox
                        # strips it from legitimate emissions by design — any
                        # frame containing it is forged, and rebinding it
                        # would skip the layer-3 gate entirely).
                        _deny=" _rf_fd _vars_env _vars_safe _fn_env _v_names _secret_token _secret_end _fn_token _fn_end _sb _tok_v _tok_ve _tok_f _tok_fe FORKRUN_TRUST_RESUME "
                        _v_names=()
                        while IFS= read -r _line; do
                            [[ -z "$_line" ]] && continue
                            _name="$(sed -nE 's/^declare -+[a-zA-Z]* +([^=]+)=.*/\1/p' <<<"$_line")"
                            [[ -z "$_name" ]] && continue
                            [[ " $_deny " == *" $_name "* ]] && continue
                            _v_names+=("$_name")
                        done <<<"$_vars_env"
                        # (3b) Round-trip re-render. Airtight because
                        # `declare -p` escapes $, backtick, and " in values:
                        # the re-rendered frame cannot contain an executable
                        # command substitution — any unescaped $(...) in a
                        # forgery executes inside the PATH-less restricted
                        # shell (external binaries can't resolve; rbash
                        # prohibits slashed command names), producing a value
                        # whose re-render differs from the forged text; the
                        # parent then evals only the escaped, neutralized
                        # form. An empty name list means the frame declared
                        # nothing verifiable — reject fail-closed (otherwise
                        # a bare `declare -p` would dump the helper shell's
                        # ambient variables into the parent).
                        _vars_safe=""
                        if (( ${#_v_names[@]} > 0 )); then
                            # NOTE: the work-order sketch put a 2>/dev/null on
                            # the inner declare -p, but output redirection is
                            # prohibited inside --restricted, so that form can
                            # never run. The redirect lives on the whole
                            # invocation instead (identical error-swallowing).
                            # D10: re-render shell uses the same deleted-dir
                            # PATH constructed above — one mechanism, one
                            # probe. The load-bearing guarantees are value
                            # neutralization (re-render), TRUST non-rebinding
                            # (denylist), and no parent-side execution of
                            # extracted text.
                            _vars_safe="$(env -i PATH="${_epd}" "${BASH:-bash}" --norc --noprofile --restricted -c '
                                eval "$1" || exit 1
                                shift
                                declare -p "$@"
                            ' _ "$_vars_env" "${_v_names[@]}" 2>/dev/null)"
                        fi
                        if [[ -z "$_vars_safe" ]]; then
                            echo "forkrun [ABORT]: Resume file environment verification failed or was intercepted." >&2
                            exec {_rf_fd}<&-
                            NORMAL_EXIT_FLAG=true
                            return 1
                        fi
                        eval "$_vars_safe"

                        # Preview helper (F29-B): render POST-PARSE extracted
                        # values the resume WILL execute — never raw file text.
                        # A token-knowing forger can swap FORKRUN_ORIG_ARGS as
                        # data and make the user confirm the file's benign
                        # text while the forged values execute; previewing the
                        # extracted frames closes that gap. $1 = re-rendered
                        # vars frame (safe text), $2 = fn frame text. Text
                        # only — never eval'd (INVARIANTS §15: gates inspect
                        # text, never live state). One helper, three call
                        # sites: hard-reject, soft-reject, layer-3 gate.
                        _forkrun_resume_preview() {
                            local _pv_vars="$1" _pv_fns="$2"
                            echo "  [command] (FORKRUN_ORIG_ARGS as extracted):" >&2
                            grep -E '^declare -a FORKRUN_ORIG_ARGS=' <<<"$_pv_vars" >&2 \
                                || echo "  (no FORKRUN_ORIG_ARGS in frame)" >&2
                            echo "  [setup] (FORKRUN_EXTRA_SETUP as extracted):" >&2
                            grep -E '^declare -+[^ ]* FORKRUN_EXTRA_SETUP=' <<<"$_pv_vars" >&2 \
                                || echo "  (no FORKRUN_EXTRA_SETUP in frame)" >&2
                            echo "  [functions] (first 2048 bytes of extracted fn frame):" >&2
                            if [[ -n "$_pv_fns" ]]; then
                                head -c 2048 <<<"$_pv_fns" >&2; echo >&2
                            else
                                echo "  (no functions in frame)" >&2
                            fi
                            echo "  [variables] (extracted vars frame):" >&2
                            grep -vE '^declare -a FORKRUN_ORIG_ARGS=' <<<"$_pv_vars" >&2 \
                                || echo "  (no other variables in frame)" >&2
                        }

                        # --- v3.5.0: RESUME FILE OWNERSHIP / PERMISSION GATE ---
                        # (F29-B: runs AFTER the sandbox extraction above, so
                        # both prompts preview extracted values.) The resume
                        # file encodes commands (FORKRUN_ORIG_ARGS,
                        # EXTRA_SETUP/FUNCS/VARS). Filesystem ownership is the
                        # primary trust boundary: only the file's owner should
                        # be able to dictate what a resume executes. The
                        # sandbox remains the secondary boundary against
                        # partial tampering (shared dirs, spool artifacts).
                        # Both stay.
                        if [[ "${FORKRUN_TRUST_RESUME:-0}" != "1" ]]; then
                            local _rf_uid _rf_mode _my_uid
                            read -r _rf_uid _rf_mode < <(stat -Lc '%u %04a' "$_proc_rf" 2>/dev/null)

                            if [[ -z "${_rf_uid:-}" ]]; then
                                # Cannot stat (broken symlink, race, perms):
                                # fail CLOSED. An unvalidatable command file
                                # must never auto-execute.
                                echo "forkrun [ABORT]: Cannot stat resume file '$resume_file'. Refusing auto-resume." >&2
                                exec {_rf_fd}<&-
                                NORMAL_EXIT_FLAG=true
                                return 1
                            fi

                            local _rf_reject=""
                            local _rf_reason=""
                            _my_uid=$(id -u)

                            if (( _rf_uid != _my_uid )); then
                                # Not ours: someone else's file is someone
                                # else's code. HARD reject (override: TRUST=1).
                                _rf_reject="hard"
                                _rf_reason="owned by uid ${_rf_uid} (you are ${_my_uid})"
                            elif (( (8#${_rf_mode:-0} & 8#022) != 0 )); then
                                # Ours but group/world-writable: anyone sharing
                                # the dir can rewrite it. Require chmod or trust.
                                _rf_reject="soft"
                                _rf_reason="mode ${_rf_mode} is group/world-writable"
                            fi

                            if [[ -n "$_rf_reject" ]]; then
                                echo "forkrun [SECURITY]: Resume file '$resume_file' ${_rf_reason}." >&2
                                if [[ "$_rf_reject" == "hard" ]]; then
                                    # Foreign-owned file: show what would
                                    # execute (extracted values, never raw
                                    # file text) and require explicit
                                    # confirmation. This handles the
                                    # team-shared-scratch workflow cleanly.
                                    _forkrun_resume_preview "$_vars_safe" "$_fn_env"
                                    if { true; } 2>/dev/null </dev/tty; then
                                        read -p $'\nforkrun [SECURITY]: This resume file is owned by another user. Proceed with the above? (y/N): ' -n 1 -r -t 60 </dev/tty
                                        echo >&2
                                        if [[ ! ${REPLY,,} == 'y' ]]; then
                                            echo "forkrun [ABORT]: Resume cancelled by user." >&2
                                            exec {_rf_fd}<&-
                                            NORMAL_EXIT_FLAG=true
                                            return 1
                                        fi
                                    else
                                        # No TTY (scripts, CI, unattended): fail closed
                                        echo "                   Refusing automatic resumption (no TTY to confirm)." >&2
                                        echo "                   To resume anyway: FORKRUN_TRUST_RESUME=1 frun --resume ..." >&2
                                        exec {_rf_fd}<&-
                                        NORMAL_EXIT_FLAG=true
                                        return 1
                                    fi
                                else
                                    # Soft: show what would execute, then
                                    # interactive confirm, auto-N without a TTY
                                    _forkrun_resume_preview "$_vars_safe" "$_fn_env"
                                    if { true; } 2>/dev/null </dev/tty; then
                                        read -p $'\nforkrun [SECURITY]: Resume this group/world-writable file with the above? (y/N): ' -n 1 -r -t 60 </dev/tty
                                        echo >&2
                                        if [[ ! ${REPLY,,} == 'y' ]]; then
                                            echo "forkrun [ABORT]: Resume cancelled by user." >&2
                                            exec {_rf_fd}<&-
                                            NORMAL_EXIT_FLAG=true
                                            return 1
                                        fi
                                    else
                                        echo "forkrun [ABORT]: No TTY to confirm. Fix with: chmod go-w '$resume_file'" >&2
                                        echo "                Or set FORKRUN_TRUST_RESUME=1 for unattended resumption." >&2
                                        exec {_rf_fd}<&-
                                        NORMAL_EXIT_FLAG=true
                                        return 1
                                    fi
                                fi
                            fi
                        fi

                        local has_custom_vars=0
                        for var in ${FORKRUN_EXTRA_VARS:-}; do
                            if [[ "$var" != "FORKRUN_EXTRA_VARS" && "$var" != "FORKRUN_EXTRA_FUNCS" && "$var" != "FORKRUN_EXTRA_SETUP" ]]; then
                                has_custom_vars=1
                                break
                            fi
                        done

                        if [[ ( -n "${FORKRUN_EXTRA_SETUP:-}" || -n "${FORKRUN_EXTRA_FUNCS:-}" || "${has_custom_vars:-0}" == "1" ) && "${FORKRUN_TRUST_RESUME:-0}" != "1" ]]; then
                            # F29-B: preview what WOULD execute — the extracted
                            # frames as text, never live state. The fn frame is
                            # still uneval'd here by design, so `declare -f`
                            # would show the CALLER's functions, not the
                            # resume's — previewing the frame shows the truth.
                            _forkrun_resume_preview "$_vars_safe" "$_fn_env"

                            # Check if we have an interactive terminal to prompt the user
                            if { true; } 2>/dev/null </dev/tty; then
                                read -p $'\nforkrun [SECURITY]: The resume file contains custom setup commands, functions, or variables (previewed above). Execute them?\n(y/N): ' -n 1 -r -t 60 </dev/tty
                                echo >&2
                            else
                                REPLY="N"
                                echo "forkrun [SECURITY]: Custom setup commands detected in resume file, but no interactive TTY is available." >&2
                                echo "Set FORKRUN_TRUST_RESUME=1 to allow unattended resumption." >&2
                            fi

                            if [[ ! ${REPLY,,} == 'y' ]]; then
                                echo "forkrun [ABORT]: User rejected setup commands. Resumption cancelled." >&2
                                exec {_rf_fd}<&-
                                NORMAL_EXIT_FLAG=true
                                return 1
                            fi
                        fi
                        # FRAME-SPLIT (cont.): the gate has passed (user confirmed
                        # or TRUST=1) — NOW define functions. But hostile function
                        # text can shadow the builtins the orchestrator itself
                        # depends on (printf, eval, declare...). Re-assert the
                        # shadow-critical builtins via `builtin` is not enough —
                        # function names take precedence. So: define the functions
                        # in a NAMESPACE ISOLATED subshell — no. Simplest robust:
                        # unshadow what we ourselves call, by deleting any
                        # same-named function the frame defined for the exact
                        # builtins the orchestrator uses post-gate:
                        eval "$_fn_env"
                        # The orchestrator's own codegen depends on these builtins;
                        # a resume file has no legitimate reason to shadow them.
                        #unset -f printf echo read declare eval unset export set 2>/dev/null

                        if (( ${#FORKRUN_ORIG_ARGS[@]} > 0 )); then
                            local _is_sweep=false
                            for var in "${FORKRUN_ORIG_ARGS[@]}"; do
                                if [[ "$var" == ":::" || "$var" == "::::" ]]; then _is_sweep=true; break; fi
                            done

                            if $_is_sweep; then
                                # Export the restored environment to the nested sweep process
                                for var in ${FORKRUN_EXTRA_VARS:-}; do
                                    [[ "$var" != "FORKRUN_EXTRA_VARS" && "$var" != "FORKRUN_EXTRA_FUNCS" && "$var" != "FORKRUN_EXTRA_SETUP" ]] && export "$var"
                                done
                                export FORKRUN_EXTRA_VARS FORKRUN_EXTRA_FUNCS FORKRUN_EXTRA_SETUP FORKRUN_RETRY_LIMIT

                                for func in ${FORKRUN_EXTRA_FUNCS:-}; do
                                    export -f "$func" 2>/dev/null || true
                                done

                                exec {_rf_fd}<&-
                                # Restart the sweep pipeline
                                frun --resume "$resume_file" "${FORKRUN_ORIG_ARGS[@]}"
                                return $?
                            fi

                            # Set positional parameters: keep resume_file at $1 so the bottom
                            # 'shift' safely drops it, then append the original arguments.
                            set -- "" "${FORKRUN_ORIG_ARGS[@]}"

                            # Execute the user's custom setup environment hooks
                            [[ -n "${FORKRUN_EXTRA_SETUP:-}" ]] && eval "${FORKRUN_EXTRA_SETUP}"
                        fi
                    else
                        # W-REL6-1.1: provenance gate for the explicit-command
                        # form (extra args present, so $# != 1). Before this
                        # wave the $# == 1 auto-resume block above was the
                        # ONLY gate: any additional argument skipped the
                        # ownership/permission/consent checks while the
                        # stream coordinates (HORIZON/STDOUT_BYTES, parsed
                        # above) were still honored at ring_set_resume — a
                        # world-writable checkpoint's truncation took effect
                        # silently. The coordinates cross here, so the
                        # filesystem provenance boundary must hold here too.
                        # No code frames cross in this form (ORIG_ARGS,
                        # SETUP and FUNCS are never restored when a command
                        # is given explicitly), so there is nothing to
                        # preview beyond the honored coordinates — but the
                        # owner/mode trust decision is identical to the
                        # auto-resume path: TRUST=1 (or an interactive yes)
                        # passes, anything else fails closed.
                        if [[ "${FORKRUN_TRUST_RESUME:-0}" != "1" ]]; then
                            local _rf_uid_x _rf_mode_x _rf_reject_x _rf_reason_x _my_uid_x
                            read -r _rf_uid_x _rf_mode_x < <(stat -Lc '%u %04a' "$_proc_rf" 2>/dev/null)

                            if [[ -z "${_rf_uid_x:-}" ]]; then
                                # Cannot stat (broken symlink, race, perms):
                                # fail CLOSED, mirroring the auto-resume path.
                                echo "forkrun [ABORT]: Cannot stat resume file '$resume_file'. Refusing resumption with explicit command." >&2
                                exec {_rf_fd}<&-
                                NORMAL_EXIT_FLAG=true
                                return 1
                            fi

                            _my_uid_x=$(id -u)

                            if (( _rf_uid_x != _my_uid_x )); then
                                # Not ours: someone else's file is someone
                                # else's truncation. HARD reject.
                                _rf_reject_x="hard"
                                _rf_reason_x="owned by uid ${_rf_uid_x} (you are ${_my_uid_x})"
                            elif (( (8#${_rf_mode_x:-0} & 8#022) != 0 )); then
                                # Ours but group/world-writable: anyone
                                # sharing the dir can rewrite it.
                                _rf_reject_x="soft"
                                _rf_reason_x="mode ${_rf_mode_x} is group/world-writable"
                            fi

                            if [[ -n "${_rf_reject_x:-}" ]]; then
                                echo "forkrun [SECURITY]: Resume file '$resume_file' ${_rf_reason_x}." >&2
                                echo "  [coordinates honored from this file]: HORIZON=${FORKRUN_RESUME_HORIZON:-unset} STDOUT_BYTES=${FORKRUN_RESUME_STDOUT_BYTES:-unset}" >&2
                                if { true; } 2>/dev/null </dev/tty; then
                                    read -p $'\nforkrun [SECURITY]: Proceed with resumption using the above coordinates? (y/N): ' -n 1 -r -t 60 </dev/tty
                                    echo >&2
                                    if [[ ! ${REPLY,,} == 'y' ]]; then
                                        echo "forkrun [ABORT]: Resume cancelled by user." >&2
                                        exec {_rf_fd}<&-
                                        NORMAL_EXIT_FLAG=true
                                        return 1
                                    fi
                                else
                                    echo "                   Refusing resumption (no TTY to confirm)." >&2
                                    echo "                   Fix with: chmod go-w '$resume_file'" >&2
                                    echo "                   Or set FORKRUN_TRUST_RESUME=1 for unattended resumption." >&2
                                    exec {_rf_fd}<&-
                                    NORMAL_EXIT_FLAG=true
                                    return 1
                                fi
                            fi
                        fi
                    fi
                    exec {_rf_fd}<&-

                    # We intentionally do NOT call 'continue' here!
                    # This allows the loop to hit the 'shift' at the bottom of the case statement,
                    # which will drop $1 (the resume_file) and smoothly begin parsing the
                    # newly injected FORKRUN_ORIG_ARGS on the next iteration.
                else
                    echo "forkrun [ERROR]: Resume file '$resume_file' not found." >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi ;;

            # --- LIMIT (-n 100) ---
            @(-n|--limit)?(?([= $'\t'])*))
                arg="${1##@(-n|--limit)?([= $'\t'])}";
                [[ ${arg} ]] || { shift; arg="$1"; }
                if [[ -z "${arg}" ]]; then
                    echo "forkrun [ERROR]: -n / --limit requires a value." >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi
                if [[ "$arg" == -+([0-9]) ]]; then
                    echo "forkrun [ERROR]: -n / --limit cannot be negative: '$arg'" >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi
                if ! _expand_unit "${arg}"; then
                    echo "forkrun [ERROR]: Invalid value for -n / --limit: '$arg'" >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi
                ring_init_opts+=('--limit='"$REPLY") ;;

            # --- EXACT LINES (-L 100) ---
            @(-L|--exact-lines|--LINES|--EXACT-LINES)?(?([= $'\t'])*))
                arg="${1##@(-L|--exact-lines|--LINES|--EXACT-LINES)?([= $'\t'])}";
                [[ ${arg} ]] || { shift; arg="$1"; }
                if [[ -z "${arg}" ]]; then
                    echo "forkrun [ERROR]: -L / --exact-lines requires a value." >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi
                # Reject ranges (M:N), 0, and negative values
                if [[ "$arg" == *:* || "$arg" == "0" || "$arg" == -* ]]; then
                    echo "forkrun [ERROR]: -L / --exact-lines requires a single positive integer (ranges like '$arg' are rejected; use -l for adaptive ranges)." >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi
                if ! _expand_unit "${arg}" || (( REPLY == 0 )); then
                    echo "forkrun [ERROR]: -L / --exact-lines must be a positive integer." >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi
                exact_lines_val="${REPLY}"
                last_conflict="exact_lines" ;;

            # --- LINES / BATCH (-l 1k or -l 100:1k) ---
            @(-l|--lines|--batchsize)?(?([= $'\t'])?([\+\-])+([0-9:])*([a-zA-Z])))
                arg="${1##@(-l|--lines|--batchsize)?([= $'\t'])}";
                [[ ${arg}${2//?([\+\-])+([0-9:])*([a-zA-Z])/} ]] || { shift; arg="$1"; }
                [[ ${arg} ]] && { _parse_count "lines" "${arg}" || return 1; } ;;

            # --- BYTES (-b 1M) ---
            @(-b|--bytes)?(?([= $'\t'])?([\+\-])+([0-9:])*([a-zA-Z])))
                arg="${1##@(-b|--bytes)?([= $'\t'])}";
                [[ ${arg}${2//?([\+\-])+([0-9:])*([a-zA-Z])/} ]] || { shift; arg="$1"; }
                ${is_sweep:-false} || { _parse_count "bytes" "${arg:-}" || return 1; } ;;

            # --- WORKERS (-j 4 or -j 1:8) ---
            @(-j|-P|--workers)?(?([= $'\t'])?([\+\-])+([0-9:])*([a-zA-Z])))
                arg="${1##@(-j|-P|--workers)?([= $'\t'])}";
                [[ ${arg}${2//?([\+\-])+([0-9:])*([a-zA-Z])/} ]] || { shift; arg="$1"; }
                [[ ${arg} ]] && { _parse_count "workers" "${arg}" || return 1; } ;;

            --greedy|--GREEDY)                ring_init_opts+=('--greedy') ;;

            # --- TIMEOUT (-t 5000) ---
            @(-t|--timeout)?(?([= $'\t'])+([0-9.+-])))
                arg="${1##@(-t|--timeout)?([= $'\t'])}";
                [[ ${arg}${2//+([0-9.+-])/} ]] || { shift; arg="$1"; }
                # W-REL5-A10: loud refusal on invalid timeout instead
                # of silently running with no timeout set.
                [[ ${arg} ]] && {
                    _expand_unit "${arg}" || { echo "forkrun [ERROR]: Invalid value for -t / --timeout: '${arg}'" >&2; NORMAL_EXIT_FLAG=true; return 1; }
                    ring_init_opts+=('--timeout='"${REPLY}")
                } ;;

            # --- NUMA NODES (--nodes auto) ---
            @(--nodes|--numa)?(?([= $'\t'])*))
                arg="${1##@(--nodes|--numa)?([= $'\t'])}";
                [[ ${arg} ]] || { shift; arg="$1"; }
                [[ ${arg} ]] && { parsed_numa_nodes_arg="${arg}"; last_conflict="nodes"; } ;;

            # --- DPL NUMA-BLIND (--dpl-numa-blind, Track 3) ---
            # Placement-free DPL: no executor affinity/mempolicy, no
            # scanner/indexer/worker pinning; shard architecture and
            # publication unchanged.  Requires DPL ingest (validated
            # before ring_init below, loudly).
            --dpl-numa-blind)
                DPL_NUMA_BLIND=1 ;;

            # --- DPL ZERO-COPY (--dpl-zero-copy, rental-prep) ---
            --dpl-zero-copy)
                DPL_ZERO_COPY=1 ;;
            --dpl-pread)
                DPL_PREAD=1 ;;

            # --- ORDER (-o buffered) ---
            @(-o|--order)?(?([= $'\t'])@(realtime|unbuffered|buffered|atomic|order?(ed))))
                arg="${1##@(-o|--order)?([= $'\t'])}";
                [[ ${arg}${2//@(realtime|unbuffered|buffered|atomic|order?(ed))/} ]] || { shift; arg="$1"; }
                case "${arg}" in
                    realtime|unbuffered) order_mode='realtime' ;;
                    buffered|atomic)     order_mode='buffered' ;;
                    order|ordered|'')    order_mode='ordered'  ;;
                    *)                   order_mode='buffered' ;;
                esac  ;;

            # --- DELIMITER (-d x) ---
            @(-d|--delim|--delimiter)?(?([= $'\t'])*))
                arg="${1##@(-d|--delim|--delimiter)?([= $'\t'])}";
                if [[ -z "${arg}" && "$1" == @(-d|--delim|--delimiter) ]]; then
                    shift; arg="$1";
                fi
                ${is_sweep:-false} || delimiter_val="${arg:0:1}" ;;

            # --- HALT (--halt) ---
            @(--halt)?(?([= $'\t'])*))
                arg="${1##@(--halt)?([= $'\t'])}";
                [[ ${arg} ]] || { shift; arg="$1"; }
                [[ ${arg} ]] && ring_init_opts+=("--halt=${arg}") ;;

            # help system
            -h|-\?|--help|--help=*|--usage)  _frun_displayHelp "$1";  return 0  ;;

            -V|--version|--VERSION)
                # W-REL5-A11: single-sourced version. The engine
                # ring_version builtin is authoritative when loaded;
                # otherwise read META (beside this file when running
                # sourced, else beside the invocation cwd, which is
                # the repo root in dev flows; BASH_SOURCE is -- in
                # the cleanroom). The static string is a last resort
                # only, never the source of truth.
                if [[ "$(type -t ring_version 2>/dev/null)" == "builtin" ]]; then
                    printf 'forkrun %s\n' "$(ring_version)"
                else
                    _fr_src="${BASH_SOURCE[0]:-}"
                    case "$_fr_src" in */*) _fr_meta="${_fr_src%/*}/META" ;; *) _fr_meta="./META" ;; esac
                    _fr_version=""
                    if [[ -f "$_fr_meta" ]] && [[ "$(grep -E '^NAME:' "$_fr_meta" | head -n 1)" == "NAME: forkrun" ]]; then
                        _fr_version="$(grep -E '^VERSION:' "$_fr_meta" | head -n 1)"
                        _fr_version="${_fr_version#VERSION: }"
                    fi
                    if [[ -n "$_fr_version" ]]; then
                        printf 'forkrun %s\n' "$_fr_version"
                    else
                        echo 'forkrun v3.6.0'
                    fi
                    unset _fr_src _fr_meta _fr_version
                fi
                return 0  ;;

            --) shift; break ;;

            *) break ;;
        esac
        shift
    done
    unset arg

    # --- SWEEP CONFIG LOCK ---
    if ${is_sweep:-false}; then
        if [[ -n "${exact_lines_val:-}" || " ${ring_init_opts[*]} " == *" --lines"* ]]; then
            echo "forkrun [WARNING]: Batch sizes (-l / -L) are forced to 1 when using parameter sweeps (:::). Your setting is ignored." >&2
        fi
        exact_lines_val=1
        ring_init_opts+=("--exact-lines" "--lines0=1" "--lines-max=1")
    fi

    # --- AST MANIPULATION FOR BASH FUNCTIONS ---
    declare -F -- "$1" &>/dev/null 2>&1 && is_func_flag=true
    if [[ -n "$1" ]] && ${is_func_flag}; then
        local func_def body body_start body_trimmed test_body
        func_def="$(declare -f -- "$1")"

        # 1. Extract the contents inside the global { ... }
        body="${func_def#*\{}"
        body="${body%\}}"

        # Trim leading and trailing whitespace
        body_trimmed="${body##+([[:space:]])}"
        body_trimmed="${body_trimmed%%+([[:space:]])}"

        # 2. Check if it visually starts and ends with parentheses
        if [[ "$body_trimmed" == \(*\) ]]; then
            # Strip the very first '(' and the very last ')'
            test_body="${body_trimmed#\(}"
            test_body="${test_body%\)}"

            # 3. THE GENIUS CHECK: Ask the Bash parser if this is valid!
            # We run this in a subshell to keep the environment perfectly clean.
            # Explicit newlines prevent trailing comments from breaking the brace.
            if ( "${BASH:-bash}" -O extglob -n -c "function _frun_syntax_check() {"$'\n'"${test_body}"$'\n'"}" ) >/dev/null 2>&1; then
                # It is a verified global subshell!
                # Strip the last ')' and inject 'true' safely inside it.
                retry_nonzero_exit_flag=true
                body_start="${body_trimmed%?}"
                eval "${func_def%%\{*}"'{'$'\n'"${body_start}"$'\n''true'$'\n'')'$'\n''}'
            fi
        fi

        unset func_def body body_start body_trimmed test_body
    fi

    ${extglob_was_set} || shopt -u extglob

    # W-REL6-5.2: the verbose toc()/tStart timing pair was dead code
    # (defined in both branches, never called) -- removed.

    : "${nWorkersMax:=0}"

    # Resolve Default Modes
    [[ -z ${stdin_flag} ]] && {
        if ${byte_mode_flag:-false}; then
           stdin_flag=true
        else
           stdin_flag=false
        fi
    }

    if ${stdin_flag:-false}; then
        unsafe_flag=false
        ring_init_opts+=('--stdin')
    elif ${byte_mode_flag:-false}; then
        : "${stdin_flag:=true}"
        ring_init_opts+=('--stdin')
    elif ${unsafe_flag:-false}; then
        stdin_flag=false
    fi

    ${byte_mode_flag:-false} && ring_init_opts+=('--lines=x')

    ring_init_opts+=("--delim=${delimiter_val}")

    [[ "${order_mode}" == "realtime" ]] || ring_init_opts+=('--out=fd_out')

    if ${byte_mode_flag:-false} && [[ -n "${exact_lines_val:-}" ]]; then
        echo "forkrun [WARNING]: -L (exact lines) overrides -b (byte mode chunking). Data will still be delivered via stdin as -b implies." >&2
        byte_mode_flag=false
        stdin_flag=true
    fi

    # --- NUMA Node Discovery and Topology Mapping ---
    : "${parsed_numa_nodes_arg:=auto}"

    _forkrun_build_numa_map() {
        local req c
        local -a online map parts req_list
        req="$1"

        # NEW: Explicit Global UMA (No Pinning)
        if [[ "$req" == "@0" || "$req" == "0" || "$req" == "uma" || "$req" == "none" ]]; then
            export FORKRUN_NUM_NODES=1
            numa_map_str=""
            return 0
        fi

        if [[ -r /sys/devices/system/node/online ]]; then
            local raw; read -r raw < /sys/devices/system/node/online
            if [[ -n "$raw" ]]; then
                IFS=',' read -ra parts <<< "$raw"
                for p in "${parts[@]}"; do
                    if [[ "$p" == *-* ]]; then
                        for (( i=${p%%-*}; i<=${p##*-}; i++ )); do online+=("$i"); done
                    else
                        online+=("$p")
                    fi
                done
            fi
        fi
        (( ${#online[@]} == 0 )) && online=(0)

        map=()
        if [[ "$req" == "auto" ]]; then
            map=("${online[@]}")
        elif [[ "$req" == @* ]]; then
            # Oversubscribe / Forced Count mode: --nodes=@N
            c="${req#@}"
            # F30: mirror the C-side ceiling (meta_ring capacity, C3-fix)
            # so --nodes=@513 is rejected with a clean error at the call
            # site instead of a loud engine failure mid-pipeline.
            # Bounded regex ^[0-9]{1,9}$ ensures no oversized literal triggers
            # bash arithmetic errors or causes silent UMA degradation.
            if [[ ! "$c" =~ ^[0-9]{1,9}$ ]] || (( c > 512 || c < 1 )); then
                echo "forkrun [ERROR]: --nodes=@N must be an integer between 1 and 512 (meta_ring capacity); got $c" >&2
                FORKRUN_NUM_NODES=1
                numa_map_str=""
                return 1
            fi
            for (( i=0; i<c; i++ )); do map+=("${online[ i % ${#online[@]} ]}"); done
        elif [[ "$req" == *[,:\-]* ]]; then
            # Explicit list mode
            IFS=',' read -ra parts <<< "${req//:/,}"
            for p in "${parts[@]}"; do
                if [[ "$p" == *-* ]]; then
                    for (( i=${p%%-*}; i<=${p##*-}; i++ )); do req_list+=("$i"); done
                else
                    req_list+=("$p")
                fi
            done
            # Intersect against genuinely online physical nodes
            for r in "${req_list[@]}"; do
                for o in "${online[@]}"; do
                    if (( r == o )); then map+=("$r"); break; fi
                done
            done
            (( ${#map[@]} == 0 )) && map=("${online[0]}")
        else
            # Standard Count mode
            c="$req"
            for (( i=0; i<c && i<${#online[@]}; i++ )); do map+=("${online[i]}"); done
            (( ${#map[@]} == 0 )) && map=("${online[0]}")
        fi

        # Fast native array join
        local IFS=','
        numa_map_str="${map[*]}"
        export FORKRUN_NUM_NODES="${#map[@]}"

        # NEW: If 'auto' discovered a 1-node machine, skip explicit pinning
        if [[ "$req" == "auto" && "$FORKRUN_NUM_NODES" == 1 ]]; then
            numa_map_str=""
        fi
    }

    local numa_map_str
    # F30: the @N branch of _forkrun_build_numa_map rejects @N > 512
    # (mirroring the C-side meta_ring ceiling). Propagate that failure at
    # the call site — otherwise the reset state would silently downgrade
    # an out-of-range @N request to a UMA run. Established early-fatal
    # pattern: NORMAL_EXIT_FLAG=true so no spurious "Pipeline aborted"
    # checkpoint is written for a pipeline that never ran.
    _forkrun_build_numa_map "$parsed_numa_nodes_arg" || {
        echo "forkrun [ERROR]: invalid --nodes topology" >&2
        NORMAL_EXIT_FLAG=true
        return 1
    }

    # PHYSICS FIX: Small File NUMA Starvation Prevention
    # If the input is a regular file and is too small to benefit from NUMA,
    # downgrade to UMA (unless the user explicitly specified --nodes list).
    if [[ "${parsed_numa_nodes_arg}" == "auto" ]] && [[ -f /dev/stdin ]] && (( FORKRUN_NUM_NODES > 1 )); then
        local orig_pos file_size
        if ring_lseek 0 0 SEEK_CUR orig_pos; then
            if ring_lseek 0 0 SEEK_END file_size; then
                local remaining_bytes=$(( file_size - orig_pos ))
                if (( remaining_bytes > 0 && remaining_bytes < FORKRUN_NUM_NODES * 8192 )); then
                    parsed_numa_nodes_arg="1"
                    _forkrun_build_numa_map "1"
                fi
            fi
            ring_lseek 0 "${orig_pos}" SEEK_SET orig_pos
        fi
    fi

    # --- -L vs NUMA: v3.5.0 — native NUMA support (scanner-handoff chain) ---
    # Exact batches are now preserved in NUMA mode: the cum_lines chain gates
    # scanning (serialized across node scanners), and a batch of L lines may
    # straddle a chunk boundary (1..L-1 lines of cross-socket traffic per
    # boundary — the price of exactness). Sweeps still run UMA: they need
    # L=1 per batch and the flat pipeline is the right tool for that.
    if ${is_sweep:-false} && (( FORKRUN_NUM_NODES > 1 )); then
        _forkrun_build_numa_map "1"
    fi

    # If exact_lines_val survived (either it was UMA, or we forced UMA), apply it
    if [[ -n "${exact_lines_val:-}" ]]; then
        _parse_count "lines" "${exact_lines_val}"
        ring_init_opts+=("--exact-lines")
    fi

    # --- WORKER-COUNT SENTINEL RESOLUTION (topology-aware) ---
    #   0  = default max -> max(nproc, active_nodes)      [>= 1 worker/node]
    #   -1 = hard max    -> max(2*nproc, 2*active_nodes)  [>= 2 workers/node]
    case "${nWorkersMax}" in
        -1) nWorkersMax=$(( $(nproc) * 2 > FORKRUN_NUM_NODES * 2 ? $(nproc) * 2 : FORKRUN_NUM_NODES * 2 )) ;;
        0)  nWorkersMax=$(( $(nproc) > FORKRUN_NUM_NODES ? $(nproc) : FORKRUN_NUM_NODES )) ;;
    esac

    # --- WORKER / NUMA RECONCILIATION ---
    # Ensure no NUMA node is left with 0 workers (which causes starvation/hangs).
    if (( FORKRUN_NUM_NODES > 1 && nWorkersMax < FORKRUN_NUM_NODES )); then
        if [[ "${parsed_numa_nodes_arg}" == "auto" ]]; then
            _forkrun_build_numa_map "$nWorkersMax"
        else
            nWorkersMax=$FORKRUN_NUM_NODES
        fi
    fi

    if [[ -n "$numa_map_str" ]]; then
        ring_init_opts+=("--numa-map=$numa_map_str")
    fi

    # Clear any output-slot array from a previous in-process run so the
    # ceiling clamp below measures THIS engine's provisioned slots, not a
    # stale (possibly larger) count left by an earlier call.
    [[ "${order_mode}" == "realtime" ]] || fd_out=()

    # Track 3: --dpl-numa-blind (or preset FORKRUN_NUMA_BLIND=1) arms
    # the engine's init-time env read.  Blind without DPL ingest is a
    # loud error, never a silent ignore.  Export BEFORE ring_init so
    # the engine global is set for every forked child.
    if [[ "${DPL_NUMA_BLIND:-0}" == 1 || "${FORKRUN_NUMA_BLIND:-}" == 1 ]]; then
        if [[ "${FORKRUN_NUMA_INGEST:-}" != "distributed-pwrite-lazy" ]]; then
            echo "forkrun [ERROR]: --dpl-numa-blind requires DPL ingest (FORKRUN_NUMA_INGEST=distributed-pwrite-lazy)" >&2
            NORMAL_EXIT_FLAG=true
            return 1
        fi
        DPL_NUMA_BLIND=1
        export FORKRUN_NUMA_BLIND=1
    fi
    if [[ "${DPL_PREAD:-0}" == 1 && "${DPL_ZERO_COPY:-0}" == 1 ]]; then
        echo "forkrun [ERROR]: --dpl-pread and --dpl-zero-copy are mutually exclusive" >&2
        NORMAL_EXIT_FLAG=true
        return 1
    fi
    if [[ "${DPL_PREAD:-0}" == 1 && "${FORKRUN_NUMA_INGEST:-}" != "distributed-pwrite-lazy" ]]; then
        echo "forkrun [ERROR]: --dpl-pread requires DPL ingest (FORKRUN_NUMA_INGEST=distributed-pwrite-lazy)" >&2
        NORMAL_EXIT_FLAG=true
        return 1
    fi
    if [[ "${DPL_ZERO_COPY:-0}" == 1 || "${FORKRUN_NUMA_INGEST_ZC:-}" == 1 ]]; then
        if [[ "${FORKRUN_NUMA_INGEST:-}" != "distributed-pwrite-lazy" ]]; then
            echo "forkrun [ERROR]: --dpl-zero-copy requires DPL ingest (FORKRUN_NUMA_INGEST=distributed-pwrite-lazy)" >&2
            NORMAL_EXIT_FLAG=true
            return 1
        fi
        DPL_ZERO_COPY=1
        export FORKRUN_NUMA_INGEST_ZC=1
    fi

    # Initialize Ring
    # F30: ring_init validates topology (e.g. --nodes=@N above the 512
    # meta_ring ceiling returns EXECUTION_FAILURE). Running on without the
    # ring leaves g_state/state NULL and the next engine builtin
    # dereferences them — SIGSEGV instead of a clean error. Mirror of the
    # established early-fatal pattern: NORMAL_EXIT_FLAG=true prevents the
    # spurious "Pipeline aborted" checkpoint for a pipeline that never ran.
    ring_init "${ring_init_opts[@]}" || {
        echo "forkrun [ERROR]: ring_init failed (invalid topology or option combination)" >&2
        NORMAL_EXIT_FLAG=true
        return 1
    }
    : "${FORKRUN_NUM_NODES:=1}" # Fallback safety

    # --- WORKER CEILING RECONCILIATION ---
    # ring_init clamps the requested worker count to its topology ceiling
    # (2 * usable cores, affinity/cgroup aware) and creates exactly that
    # many --out slots. The frontend's -j value is not clamped by
    # ring_init, so without this a request above the ceiling spawns
    # workers whose RING_WID indexes past fd_out: their stdout redirect
    # fails as "ambiguous redirect", the worker exits having emitted
    # nothing, and ordered output is silently short. fd_out is the
    # authority — it is allocated from the engine's clamped ceiling.
    if [[ "${order_mode}" != "realtime" ]] && (( ${#fd_out[@]} > 0 )) && (( nWorkersMax > ${#fd_out[@]} )); then
        echo "forkrun [WARNING]: requested worker maximum ${nWorkersMax} exceeds this topology's engine ceiling (${#fd_out[@]} output slots); capping at ${#fd_out[@]}." >&2
        nWorkersMax=${#fd_out[@]}
    fi

    # Create Data Memfd
    # W-REL5-A6: an unchecked failure here used to surface as a bare
    # redirection error before the EXIT trap installed, with no
    # checkpoint, no cleanup and no diagnostic. Fail loudly instead.
    ring_memfd_create ingress_memfd 1 || {
        echo "forkrun [FATAL]: ring_memfd_create failed for the ingress memfd (fd exhaustion? check RLIMIT_NOFILE via ulimit -n, currently $(ulimit -n); memfd denials also appear in dmesg)." >&2
        NORMAL_EXIT_FLAG=true
        return 1
    }

    # NEW: Apply Checkpoint if Resuming
    # W-REL5-A6: ring_set_resume failure used to fall through silently
    # and run on uninitialized resume state. Fail loudly instead.
    # Braced so a false resume_flag cannot trip the OR branch.
     ${resume_flag} && {
         ring_set_resume "$FORKRUN_RESUME_HORIZON" "$FORKRUN_RESUME_STDOUT_BYTES" "${FORKRUN_RESUME_JAGGED[@]}" || {
             echo "forkrun [FATAL]: ring_set_resume failed (horizon ${FORKRUN_RESUME_HORIZON:-unset}, stdout_bytes ${FORKRUN_RESUME_STDOUT_BYTES:-unset}); refusing to run on uninitialized resume state." >&2
             NORMAL_EXIT_FLAG=true
             return 1
         }
     }

    # # # # # MAIN # # # # #
    {
        trap '
            status=${_ret_val:-$?}

            # CRITICAL: Gracefully terminate TUI before unmapping shared memory
            if [[ -n "${TUI_PID:-}" ]]; then
                kill -TERM "$TUI_PID" 2>/dev/null
                wait "$TUI_PID" 2>/dev/null
            fi

            if ! ${NORMAL_EXIT_FLAG:-false}; then
                echo "forkrun [FATAL]: Pipeline aborted. Generating checkpoint..." >&2
                ${NORMAL_EXIT_FLAG:-true} || ring_abort

                local _target_chk="${checkpoint_file:-.forkrun_resume}"
                # v3.5.0: atomic publication — write to a temp sibling, then
                # rename. Readers see either the old complete file or the new
                # complete file, never a torn one. If ANY stage of content
                # generation fails, publish NOTHING (keep the previous
                # checkpoint intact) rather than a header-less fragment.
                # W-REL3/R18: mktemp (O_EXCL regular file, mode 600),
                # never a predictable ".tmp.$$" name — a pre-planted
                # symlink at a predictable path used to be followed by
                # the redirect/append/chmod below (arbitrary overwrite +
                # chmod 600 of the link target). mktemp in the SAME dir
                # keeps the rename atomic; failure publishes nothing.
                local _target_tmp=""
                _target_tmp="$(mktemp "${_target_chk}.tmp.XXXXXX" 2>/dev/null)" || _target_tmp=""
                local _publish_ok=0
                if [[ -n "$_target_tmp" ]] && ring_dump_resume > "$_target_tmp"; then
                    _publish_ok=1
                    local FORKRUN_EXTRA_DEFS=""
                    for nn in ${FORKRUN_EXTRA_FUNCS:-}; do
                        declare -F -- "${nn}" &>/dev/null && FORKRUN_EXTRA_DEFS+=$'"'"'\n'"'"'"$(declare -f -- "${nn}")"
                    done
                    for vv in ${FORKRUN_EXTRA_VARS:-}; do
                        declare -p -- "${vv}" &>/dev/null && FORKRUN_EXTRA_DEFS+=$'"'"'\n'"'"'"$(declare -p -- "${vv}")"
                    done

                    declare -p -- FORKRUN_ORIG_ARGS 2>/dev/null >> "$_target_tmp"
                    [[ -n "${FORKRUN_RETRY_LIMIT:-}" ]] && declare -p -- FORKRUN_RETRY_LIMIT 2>/dev/null >> "$_target_tmp"
                    [[ -n "${FORKRUN_EXTRA_VARS:-}"  ]] && declare -p -- FORKRUN_EXTRA_VARS 2>/dev/null >> "$_target_tmp"
                    [[ -n "${FORKRUN_EXTRA_FUNCS:-}" ]] && declare -p -- FORKRUN_EXTRA_FUNCS 2>/dev/null >> "$_target_tmp"
                    [[ -n "${FORKRUN_EXTRA_SETUP:-}" ]] && declare -p -- FORKRUN_EXTRA_SETUP 2>/dev/null >> "$_target_tmp"
                    [[ -n "${FORKRUN_EXTRA_DEFS:-}"  ]] && declare -p -- FORKRUN_EXTRA_DEFS 2>/dev/null >> "$_target_tmp"
                    chmod 600 "$_target_tmp" 2>/dev/null
                    mv -f "$_target_tmp" "$_target_chk" 2>/dev/null || _publish_ok=0
                fi
                [[ "$_publish_ok" == 0 && -n "$_target_tmp" ]] && rm -f "$_target_tmp" 2>/dev/null

                # W-REL6-1.3: resume hint with --resume BEFORE the command.
                # The parse loop breaks at the first non-flag word (*), so
                # a trailing flag would reach the user command as literal
                # argv and corrupt output. FORKRUN_RESUME_CMDLINE is the
                # entry argv pre-rendered %q-quoted above; only the
                # checkpoint path is joined here, inline at each echo so
                # no trap-body temporary is introduced.
                # NOTE: single-quoted trap body — no single quotes below,
                # not even in comments.
                if [[ "${order_mode}" != "realtime" ]]; then
                    local safe_bytes="$(grep -E '^FORKRUN_RESUME_STDOUT_BYTES=' "$_target_chk" 2>/dev/null)"
                    safe_bytes="${safe_bytes#*=}"
                    if [[ -n "$safe_bytes" && "$_publish_ok" == 1 ]]; then
                        echo "forkrun: To resume safely, truncate your output file to exactly ${safe_bytes} bytes," >&2
                        echo "         then re-run (with --resume BEFORE your command):" >&2
                        echo "             frun --resume $(printf %q "$_target_chk")${FORKRUN_RESUME_CMDLINE:-}" >&2
                    else
                        echo "forkrun: Checkpoint generation FAILED; previous checkpoint (if any) left untouched." >&2
                        echo "         Re-run with --resume ${_target_chk} BEFORE your command to retry from the last good state." >&2
                    fi
                else
                    if [[ "$_publish_ok" == 1 ]]; then
                        echo "forkrun: Warning - Realtime mode (-u) checkpoint generated." >&2
                        echo "         Resuming will result in some duplicate lines at the failure boundary (At-Least-Once semantics)." >&2
                        echo "         Re-run (with --resume BEFORE your command):" >&2
                        echo "             frun --resume $(printf %q "$_target_chk")${FORKRUN_RESUME_CMDLINE:-}" >&2
                    else
                        echo "forkrun: Checkpoint generation FAILED; previous checkpoint (if any) left untouched." >&2
                        echo "         Re-run with --resume ${_target_chk} BEFORE your command to retry from the last good state." >&2
                    fi
                fi
            fi
            # Clean up memory only AFTER the trap is done with it!
            ring_destroy 2>/dev/null
            return $status
        ' EXIT

_forkrun_checkpoint_signal() {
    # v3.5.0: record the signal; do NOT exit here. The reactor loop
    # observes _fr_signalled on its next iteration (≤100ms latency via
    # ring_poll's bounded timeout) and enters the standard ABORT shutdown:
    # fd choreography, wait, frozen ledger, then EXIT trap checkpoints.
    _fr_signalled="$1"
    _ret_val="$2"
    NORMAL_EXIT_FLAG=false
    echo "forkrun [WARN]: Caught SIG${1}. Freezing pipeline..." >&2
    ring_abort
}
        trap '_forkrun_checkpoint_signal HUP  129' HUP
        trap '_forkrun_checkpoint_signal INT  130' INT
        trap '_forkrun_checkpoint_signal QUIT 131' QUIT

        if (( preempt_mode == 1 )); then
            trap '_forkrun_checkpoint_signal TERM 143' TERM
            trap '_forkrun_checkpoint_signal USR1 138' USR1
            trap '_forkrun_checkpoint_signal USR2 140' USR2
            trap '_forkrun_checkpoint_signal XCPU 152' XCPU
            trap '_forkrun_checkpoint_signal XFSZ 153' XFSZ
        else
            trap '_forkrun_checkpoint_signal TERM 143' TERM
        fi
        # Test-only cleanroom PID hook (W6). Placement is load-bearing: the
        # write doubles as a READINESS signal — when this file appears, the
        # signal traps are guaranteed installed, so signal tests wait on the
        # file instead of sleeping and guessing PIDs (a signal arriving before
        # trap installation was R10's clean-143-without-checkpoint failure).
        # The signal-state locals MUST be initialized before this write: the
        # reactor's own `local _ret_val=0; local _fr_signalled=""` used to run
        # ~500 lines later, so a signal landing in the spawn window had its
        # trap-recorded values reset to ""/0 and the abort exited 1 with a
        # checkpoint instead of the trapped code (deterministic on slow
        # targets where the spawn window spans seconds; rare natively).
        local _ret_val=0
        local _fr_signalled=""
        [[ -n "${FORKRUN_TEST_CLEANROOM_PIDFILE:-}" ]] && echo "$BASHPID" > "$FORKRUN_TEST_CLEANROOM_PIDFILE"
        ring_pipe fd_spawn_r fd_spawn_w

        # SPAWN BACKGROUND PROCESSES

        # --- 1. RING FALLOW ---
        ring_pipe fd_fallow_r fd_fallow_w

        # --- 2 & 3. THE PRODUCER PLUMBING ---
            declare -a fd_scan_death_r fd_scan_death_w SCANNER_P
            declare -a fd_indexer_death_r fd_indexer_death_w INDEXER_P
            declare fd_ingest_death_r fd_ingest_death_w INGEST_P
            ring_pipe fd_trap_ack_r fd_trap_ack_w

            if (( FORKRUN_NUM_NODES > 1 )); then
                # NUMA TOPOLOGICAL PIPELINE
                ordered_flag=0
                [[ "${order_mode}" == "ordered" ]] && ordered_flag=1

                # INGEST DEATH-PIPE TOPOLOGY (parity-1): fd_ingest_death_r is
                #   parent-held and polled by the reactor (ring_poll type 5)
                #   for POLLHUP on ingest SIGKILL/OOM; fd_ingest_death_w is
                #   inherited by the ingest child and closed by the parent
                #   immediately after the fork — BEFORE every indexer/scanner/
                #   fallow/order/worker fork below, so no later child can hold
                #   it and mask the ingest death (fork-order constraint,
                #   extended from the indexer note below). INGEST_P=$! is
                #   captured exactly once here; the INGEST_DEATH handler is
                #   the sole reap/classify site (single source of truth).
                # G3 launch capture (before fork; read-only identity probe
                # never moves fd0 or consumes bytes): DPL is eligible iff
                # the C dispatch would select it (env mode var) OR the
                # ring_numa_ingest entry is a user wrapper override, AND the
                # source identity is eligible. Ineligible fresh runs are
                # unaffected (abort-only on death, as before).
                DPL_RESTART_ATTEMPTED=0; DPL_LAUNCHED=0; DPL_REQUESTED=0; DPL_IDENT=""; DPL_NODES_CSV=""; DPL_Q=""
                DPL_NODES_CSV="${FORKRUN_NUMA_INGEST_NODES:-}"
                # Default must match the C engine default
                # (FR_DIST_DEFAULT_Q=2MiB) and Python's empty->C-default
                # path, or the same DPL request runs at different claim
                # granularity per frontend (external review R1-F8).
                DPL_Q="${FORKRUN_NUMA_INGEST_CLAIM:-2097152}"
                # Gauntlet (#1/#2): capture the REQUESTED configuration
                # verbatim. Attested values are COMPARED against these,
                # never silently adopted (adoption made the attach-time
                # continuity check compare attestation with itself).
                DPL_REQ_Q="$DPL_Q"; DPL_REQ_NODES="${FORKRUN_NUMA_INGEST_NODES:-}"
                _dpl_ident_out="$(ring_dpl_source_identity ${fd0} 2>/dev/null)"
                if [[ "$_dpl_ident_out" == *"eligible=1"* ]]; then
                    DPL_IDENT="${_dpl_ident_out##*ident=}"
                fi
                # Eligibility is NOT decided here (no heuristic): the actual
                # DPL entry attests into shared state; the handler validates
                # the attestation at death. DPL_IDENT alone is necessary
                # but not sufficient.
                DPL_LAUNCHED=0
                unset _dpl_ident_out
                ring_pipe fd_ingest_death_r fd_ingest_death_w || ring_abort
                if [[ "${FORKRUN_NUMA_INGEST:-}" == "distributed-pwrite-lazy" ]]; then
                    DPL_REQUESTED=1
                fi
                if [[ "${FORKRUN_NUMA_INGEST:-}" == "distributed-pwrite-lazy" && "$(type -t ring_numa_ingest 2>/dev/null)" != "function" ]]; then
                    # Canonical stock DPL launch (G4): direct builtin with the
                    # exact DPL argument vector; entry attests DPL_LAUNCH_V1.
                    # Track 3: append the blind token iff armed (flag or env).
                    dpl_blind_tok=""; [[ "${DPL_NUMA_BLIND:-0}" == 1 ]] && dpl_blind_tok="numa-blind-v1"
                    dpl_zc_tok=""; [[ "${DPL_PREAD:-0}" == 1 ]] && dpl_zc_tok="pread-v1"; [[ "${DPL_ZERO_COPY:-0}" == 1 ]] && dpl_zc_tok="zero-copy-v1"
                    ( exec {fd_ingest_death_r}<&- {fd_trap_ack_w}>&-; builtin ring_numa_ingest_distributed_pwrite_lazy ${fd0} ${fd_write} $FORKRUN_NUM_NODES "distributed-pwrite-lazy" "$DPL_NODES_CSV" "$DPL_Q" $dpl_blind_tok $dpl_zc_tok || ring_abort ) &
                else
                    ( exec {fd_ingest_death_r}<&- {fd_trap_ack_w}>&-; ring_numa_ingest ${fd0} ${fd_write} $FORKRUN_NUM_NODES $ordered_flag || ring_abort ) &
                fi
                INGEST_P=$!
                exec {fd_ingest_death_w}>&-
                # Test-only ingest PID hook (indexer pidfile pattern, :1704):
                #   parent-written from the captured $!; disabled by default.
                if [[ -n "${FORKRUN_TEST_INGEST_PIDFILE:-}" ]]; then echo "$INGEST_P" > "$FORKRUN_TEST_INGEST_PIDFILE"; fi

                # INDEXER DEATH-PIPE TOPOLOGY (preconditions gate, v1.3 §2.0):
                # fd_indexer_death_r[i]: parent-held read end, polled by the
                #   reactor for POLLHUP (kernel teardown on indexer SIGKILL/OOM).
                # fd_indexer_death_w[i]: inherited by indexer child i, closed
                #   by the parent immediately after spawn.
                # UMA/flat pipeline has no indexer_numa: arrays stay unset and
                #   the reactor's 6th arg is empty (no-op, old behavior).
                # FORK-ORDER CONSTRAINT: scanner/worker forks MUST come after
                #   every indexer write-end is closed in the parent. A later-
                #   forked child holding an earlier indexer's write end would
                #   mask that indexer's death (POLLHUP fires only when ALL
                #   write ends close). Nothing structural enforces this yet —
                #   the loop ordering below is the enforcement.
                # ABORT-PATH SYMMETRY: no per-slot teardown is wired for
                #   INDEXER_P on ring_abort paths — by design, identical to
                #   SCANNER_P: ring_abort signals the whole tree and the
                #   global `wait` after the reactor reaps every indexer;
                #   slot arrays only need to stay coherent for the reactor's
                #   live loop.
                # DEATH-CLASS FIDELITY (D2): the indexer subshell deliberately
                #   has NO `|| ring_abort` — scanners never had one either.
                #   ring_abort is a C builtin that returns EXECUTION_SUCCESS, so
                #   `|| ring_abort` would convert a GRACEFUL indexer failure
                #   into subshell exit 0, and the INDEXER_DEATH handler would
                #   classify it as a clean EOF drain: the diagnostic is lost and
                #   any FUTURE non-zero return added to ring_indexer_numa is
                #   silently absorbed. Letting the subshell exit with the
                #   indexer's own status makes the death pipe carry BOTH death
                #   classes — 0 = clean drain, non-zero = fail loud via
                #   ring_abort (reason 2: checkpoint + non-zero exit).
                for (( i=0; i<FORKRUN_NUM_NODES; i++ )); do
                    ring_pipe fd_indexer_death_r[$i] fd_indexer_death_w[$i] || ring_abort
                    (
                        exec {fd_indexer_death_r[$i]}<&- {fd_trap_ack_w}>&-
                        # Test-only indexer PID hook (same pattern as the
                        # fallow pidfile): lets chaos tests kill a specific
                        # indexer by PID instead of guessing. Appended to
                        # FORKRUN_EXTRA_VARS so it survives the exec -c
                        # cleanroom. Production runs never set it.
                        [[ -n "${FORKRUN_TEST_INDEXER_PIDFILE:-}" ]] && echo "$BASHPID" >> "$FORKRUN_TEST_INDEXER_PIDFILE"
                        ring_indexer_numa ${fd_scan} $i
                    ) &
                    INDEXER_P[$i]=$!
                    exec {fd_indexer_death_w[$i]}>&-
                done

                for (( i=0; i<FORKRUN_NUM_NODES; i++ )); do
                    ring_pipe fd_scan_death_r[$i] fd_scan_death_w[$i]
                    (
                        exec {fd_fallow_w}>&- {fd_trap_ack_w}>&-
                        ring_numa_scanner ${fd_scan} $i $fd_spawn_w $FORKRUN_NUM_NODES
                    ) &
                    SCANNER_P[$i]=$!
                    exec {fd_scan_death_w[$i]}>&-
                done

            else
                # LEGACY FLAT PIPELINE
                # INGEST DEATH-PIPE TOPOLOGY (parity-1): same contract as the
                #   NUMA launch above — pipe before the fork, child closes the
                #   read end, parent captures $! then closes its write copy
                #   before the scanner fork below.
                ring_pipe fd_ingest_death_r fd_ingest_death_w || ring_abort
                ( exec {fd_ingest_death_r}<&- {fd_trap_ack_w}>&-; ring_copy ${fd_write} ${fd0} && ring_signal || ring_abort ) &
                INGEST_P=$!
                exec {fd_ingest_death_w}>&-
                if [[ -n "${FORKRUN_TEST_INGEST_PIDFILE:-}" ]]; then echo "$INGEST_P" > "$FORKRUN_TEST_INGEST_PIDFILE"; fi
                ring_pipe fd_scan_death_r[0] fd_scan_death_w[0]
                (
                    exec {fd_spawn_r}<&- {fd_trap_ack_w}>&-
                    ring_scanner ${fd_scan} ${fd_spawn_w}
                ) &
                SCANNER_P[0]=$!
                exec {fd_scan_death_w[0]}>&-
            fi

        exec {fd_spawn_w}>&-

        (
            exec {fd_fallow_w}>&- {fd_trap_ack_w}>&-
            [[ -n "${FORKRUN_TEST_FALLOW_PIDFILE:-}" ]] && echo "$BASHPID" > "$FORKRUN_TEST_FALLOW_PIDFILE"
            fallow_args=( "${fd_fallow_r}" "${fd_write}" )
            if (( FORKRUN_NUM_NODES > 1 )); then
                ring_fallow_phys "${fallow_args[@]}" || ring_abort
            else
                ring_fallow "${fallow_args[@]}" || ring_abort
            fi
        ) &
        exec {fd_fallow_r}<&-

        # --- 4. RING ORDER ---
        [[ "${order_mode}" == "realtime" ]] || {
            # B2: Size order ack pipe to 4096 (1 page) for closed hydraulic backpressure
            ring_pipe fd_order_r fd_order_w 4096
            (
                exec {fd_order_w}>&- {fd_trap_ack_w}>&-

                order_args=( "${fd_order_r}" 'memfd' )
                [[ "${order_mode}" == "buffered" ]] && order_args+=( "unordered" )
                (( FORKRUN_NUM_NODES > 1 )) && order_args+=( "numa" )

                ring_order "${order_args[@]}" >&${fd1} || ring_abort
            ) &
            exec {fd_order_r}<&-
            export FD_ORDER_PIPE=$fd_order_w
        }

        # --- 5. RING TUI (OPTIONAL) ---
        if ${tui_flag:-false}; then
            local expected_bytes=0
            # Use -L to follow /dev/stdin symlink to the actual underlying file
            if [[ -f /dev/stdin ]]; then
                expected_bytes=$(stat -L -c %s /dev/stdin 2>/dev/null || stat -L -f %z /dev/stdin 2>/dev/null || echo 0)
            fi

            local tui_order_mode="Ordered"
            [[ "${order_mode}" == "buffered" ]] && tui_order_mode="Buffered"
            [[ "${order_mode}" == "realtime" ]] && tui_order_mode="Realtime"

            local tui_cmd="frun ${FORKRUN_ORIG_ARGS[*]}"

            # Run TUI in background, fully disconnected from stdin/stdout data streams
            ( ring_tui "$expected_bytes" "$tui_order_mode" "$tui_cmd" ) </dev/null >/dev/null 2>/dev/null &
            TUI_PID=$!
        fi

        # --- WORKER DEFINITION ---

        # NOTE: the worker code is in effect JIT compiled to remove dead code branches

        printf -v cmdline_str '%q ' "$@"

        # 1. Replace {ID} with the Worker ID, NUMA Node ID, and Worker Batch Num
        if ${insert_id_flag:-false}; then
            cmdline_str="${cmdline_str//\\\{ID\\\}/\{\${RING_NODE_ID:+\$\{RING_NODE_ID\}.\}\$\{ID\}.\$\{W_BATCH\}\}}"
        fi

        # 2. Sweep Substitutions
        if ${is_sweep:-false}; then
            # Trigger insert mode automatically if {} or {1}..{9} are detected
            if [[ "$cmdline_str" == *\\\{[1-9]\\\}* || "$cmdline_str" == *\\\{\\\}* ]]; then
                insert_args_flag=true
            fi
            for ((k=1; k<=9; k++)); do
                cmdline_str="${cmdline_str//\\\{$k\\\}/\"\${A[$((k-1))]\}\"}"
            done
        fi

        ${dry_run_flag:-false} && printf -v cmdline_str 'echo %q' "${cmdline_str}"

        ring_ack_str="ring_ack $fd_fallow_w"

        # Determine if the target command is safe for direct posix_spawn
        local cmd_type
        if ${prefer_external_flag:-false}; then
            cmd_type=$(type -Pt "$1" 2>/dev/null)
        else
            cmd_type=$(type -t "$1" 2>/dev/null)
        fi
        local use_ultra_fast_path=false
        local needs_external_error_check=true

        # Only use the fast path if it's an external file, safe mode, and no {} insertions
        if [[ "$cmd_type" == "file" ]] && ! ${unsafe_flag:-false} && ! ${insert_args_flag:-false} && ! ${is_sweep:-false}; then
            # Resolve absolute path (e.g., "grep" -> "/usr/bin/grep")
            local cmd_path=$(type -P "$1" 2>/dev/null)

            if [[ -n "$cmd_path" ]]; then
                # Check if it's a compiled binary or has a shebang
                if ring_is_spawnable "$cmd_path"; then
                    use_ultra_fast_path=true
                fi
            fi
        fi

        if [[ -n "${c_plugin_arg:-}" ]]; then
            # Ensure the user actually passed a colon!
            if [[ "$c_plugin_arg" != *:* ]]; then
                echo "forkrun [FATAL]: -C requires format 'path/to/plugin.so:function_name'" >&2
                NORMAL_EXIT_FLAG=true
                return 1
            fi

            if ${is_sweep:-false}; then
                echo "forkrun [FATAL]: C Plugins (-C) cannot be combined with multi-parameter sweeps (:::)." >&2
                NORMAL_EXIT_FLAG=true
                return 1
            fi

            # W-STDIN (v3.5.2): with -C, -s/-b select stdin delivery — the
            # plugin reads its batch from fd 0 until EOF. The mode is ambient
            # (FORKRUN_C_STDIN, inherited by workers); ring_call's CLI surface
            # is unchanged. A plugin declaring FLAG_RAW still receives the raw
            # window (RAW precedence over stdin mode). -i/-I insert-mode
            # arguments are passed as fixed plugin arguments and DO work.
            if ${stdin_flag:-false} || ${byte_mode_flag:-false}; then
                export FORKRUN_C_STDIN=1
            else
                # Explicit reset: a previous -C -s run in this shell must not
                # leak stdin mode into a later argv-mode -C invocation.
                export FORKRUN_C_STDIN=0
            fi

            # C PLUGIN PAYLOAD (ULTRA-FASTEST PATH)
            local plugin_so="${c_plugin_arg%:*}"
            local plugin_fn="${c_plugin_arg#*:}"

            type -P realpath &>/dev/null && plugin_so="$(realpath "$plugin_so")"

            # --- JIT C-COMPILER LOGIC (With Fileless Execution) ---
            local plugin_c="${plugin_so%.so}.c"

            # Recompile if .so is missing, or if .c is newer than .so
            if [[ -f "$plugin_c" && ( ! -f "$plugin_so" || "$plugin_c" -nt "$plugin_so" ) ]]; then
                if type -P gcc >/dev/null; then
                    local target_so="$plugin_so"
                    local use_memfd=false

                    # Check if we have write access to the directory
                    if [[ ! -w "${plugin_so%/*}/" ]]; then
                        use_memfd=true
                    fi

                    if $use_memfd; then
                        ${verbose_flag} && echo "forkrun [INFO]: Read-only filesystem detected. Compiling $plugin_c to memfd..." >&2
                        ring_memfd_create plugin_memfd 0
                        target_so="/proc/self/fd/$plugin_memfd"
                    else
                        ${verbose_flag} && echo "forkrun [INFO]: Auto-compiling $plugin_c -> $plugin_so" >&2
                    fi

                    rm -f "$target_so" 2>/dev/null  # Break symlinks before compile
                    # Compile directly to the target (Disk or RAM)
                    gcc -O3 -shared -fPIC -march=native "$plugin_c" -o "$target_so" || {
                        echo "forkrun [FATAL]: Auto-compilation of $plugin_c failed." >&2
                        NORMAL_EXIT_FLAG=true
                        return 1
                    }

                    if $use_memfd; then
                        # Seal the memfd to prevent tampering, and override the plugin_so path
                        ring_seal "$plugin_memfd"
                        plugin_so="$target_so"
                    fi
                else
                    echo "forkrun [FATAL]: 'gcc' is not installed to compile $plugin_c." >&2
                    NORMAL_EXIT_FLAG=true
                    return 1
                fi
            fi

            # Sanity check: Ensure we actually have a target to execute before spawning workers
            if [[ ! -f "$plugin_so" ]] && [[ ! -r "$plugin_so" ]]; then
                echo "forkrun [FATAL]: Plugin '$plugin_so' not found/readable or could not be compiled." >&2
                NORMAL_EXIT_FLAG=true
                return 1
            fi

            if [[ ${delimiter_val} ]]; then
                printf -v delimiter_str '%q' "${delimiter_val}"
            else
                delimiter_str="''"
            fi

            printf -v plugin_so_Q '%q' "${plugin_so}"
            printf -v plugin_fn_Q '%q' "${plugin_fn}"

            # D1: Fixed command-line arguments string (guarded on $# to prevent phantom argv[0]="")
            local _fixed_args_str=""
            (( $# > 0 )) && _fixed_args_str=" ${cmdline_str% }"

            # C PLUGIN PAYLOAD (ULTRA-FASTEST PATH)
            pCode='
            ring_call $fd_read $REPLY '"${delimiter_str} ${plugin_so_Q} ${plugin_fn_Q}${_fixed_args_str}"

        elif ${stdin_flag}; then
            # STDIN PAYLOAD
            if $use_ultra_fast_path; then
                # ALL-IN-C ZERO-COPY PIPELINE
                pCode='ring_exec_splice $fd_read $REPLY '"$cmdline_str"
            else
                # STANDARD BASH PIPE PIPELINE
                : "${RING_BYTES_MAX:=1000000000}" "${RING_PIPE_CAPACITY:=65536}"
                needs_external_error_check=false

                local exec_cmd_str="$cmdline_str"
                pCode='
                pipe_open_flag=0
                if (( REPLY <= RING_PIPE_CAPACITY - 4096 )); then
                    ring_pipe pr pw
                    pipe_open_flag=1
                else
                    RING_PIPE_CAPACITY_CUR=0
                fi

                # opportunistically probe the kernels granted capacity
                if (( pipe_open_flag && REPLY <= RING_PIPE_CAPACITY_CUR - 4096 )); then
                    # FAST PATH (Synchronous)
                    # Note: ring_splice "close" closes $pw internally. We only close $pr.
                    ring_splice $fd_read $pw "-" $REPLY "close" 2>/dev/null || { exec {pw}>&-; exit 200; }
                    '"$exec_cmd_str"' <&$pr'
                if ${retry_nonzero_exit_flag}; then
                    pCode+=' || exit $?'
                else
                    pCode+='
                    ret=$?
                    (( ret == 137 || ret == 139 || ret == 200 || ret == 254 )) && exit $ret'
                fi
                pCode+='
                    exec {pr}<&-
                else
                    # SLOW PATH (Asynchronous)
                    # Close both FDs so they do not leak into the pipeline
                    (( pipe_open_flag )) && exec {pr}<&- {pw}>&-
                    ( ring_splice $fd_read 1 "-" $REPLY "close" || exit 254 ) | ( '"$exec_cmd_str"' )
                    _pipe_st=("${PIPESTATUS[@]}")
                    (( _pipe_st[0] == 254 )) && exit 254'
                if ${retry_nonzero_exit_flag}; then
                    pCode+='
                    (( _pipe_st[1] != 0 )) && exit ${_pipe_st[1]}'
                else
                    pCode+='
                    ret=${_pipe_st[1]}
                    (( ret == 137 || ret == 139 || ret == 200 || ret == 254 )) && exit $ret'
                fi
                pCode+='
                fi'
            fi

        elif ${byte_mode_flag}; then
            # BYTE MODE WITHOUT PASS-BY-STDIN
            # BYTE ARGS PAYLOAD
            array_var='"${A}"'
            if ${insert_args_flag:-false}; then
                cmdline_str="${cmdline_str//\\\{\\\}/$array_var}"
            else
                cmdline_str+=" $array_var"
            fi

                pCode='
                ring_lseek $fd_read - SEEK_SET _dummy
                read -r -u $fd_read -N $REPLY A
                '"$cmdline_str"


        else
            # LINE ARGS PAYLOAD (Default)

            if $use_ultra_fast_path; then
                # ULTRA-FAST PATH: Bypass Bash AST entirely!
                if [[ ${delimiter_val} ]]; then
                    printf -v delimiter_str '%q' "${delimiter_val}"
                else
                    delimiter_str="''"
                fi

                # $cmdline_str already contains the quoted command and fixed args
                pCode='
            ring_exec $fd_read $REPLY '"${delimiter_str}"' '"$cmdline_str"
            else
                # STANDARD FAST PATH: Mapfile replacement for Shell Functions & Builtins
                array_var='"${A[@]}"'
                ${unsafe_flag} && array_var='${A[*]}'

                if ${insert_args_flag:-false}; then
                    cmdline_str="${cmdline_str//\\\{\\\}/$array_var}"
                else
                    cmdline_str+=" $array_var"
                fi

                if ${unsafe_flag}; then
                    cmdline_str="IFS=' ' ${cmdline_str}"
                fi

                if [[ ${delimiter_val} ]]; then
                    printf -v delimiter_str '%q' "${delimiter_val}"
                else
                    delimiter_str="''"
                fi

                if ${is_sweep:-false}; then
                    pCode=$'ring_map $fd_read $REPLY A ""\neval "A=(${A[0]})"\n'"$cmdline_str"
                else
                    pCode=$'ring_map $fd_read $REPLY A '"${delimiter_str}"$'\n'"$cmdline_str"
                fi
            fi
        fi

        [[ "${order_mode}" == "realtime" ]] || {
            pCode+=' >&${fd_out[$RING_WID]}'
            ring_ack_str+=' ${fd_out[$RING_WID]}'
        }

        ${needs_external_error_check} && {
           if ${retry_nonzero_exit_flag}; then
                pCode+=' || exit $?'
            else
                pCode+=' || {
            ret=$?
            (( ret == 137 || ret == 139 || ret == 200 || ret == 254 )) && exit $ret
            if (( ret == 127 )); then (( ++_fr_w127 )); fi
        }'
            fi
        }

        worker_func_src='spawn_worker() {
(
  LC_ALL=C
  set +m
  # W-STAGE1 config-injection point: these exports are the bash-frontend
  # transport into the worker-local fr_config_t, snapshotted once by
  # ring_worker inc (RING_WID/RING_NODE_ID/RING_WINCARN + RETRY_LIMIT /
  # FD_ORDER_PIPE / DEBUG via the environment). The Python frontend will
  # fill the same struct directly — no env required.
  export RING_NODE_ID="$2"
  export RING_WID="$3"
  export FD_TRAP_ACK_W="$4"
  export RING_WINCARN="$5"
  # W-REL5-D (D-SEGFIX): the feeder-child fd scrub reads the death-pipe
  # write end for this worker from environ (no bash ARRAY-struct walk in
  # the engine: head moved 24->16 in 5.1->5.2, old-bash reads fault). Set
  # beside RING_WID; ring_pipe created fd_worker_w[$3] before every
  # spawn_worker call, so this is never empty here.
  export FD_WORKER_W="${fd_worker_w[$3]:-}"

  _ring_registered=false

  trap '"'"'
    status=${trap_status:-$?}
    ${_ring_registered} && { ring_worker dec; ring_cleanup_waiter; }

    # W-PY28: cleanup-only EXIT trap. Batch recovery (output revert,
    # num_kills increment, escrow deposit) is parent-side now: the
    # parent reads the dead worker WorkerTxn record (published at
    # claim, cleared at ack) via ring_recover_worker. Doing it here
    # too would double-deposit escrow. Poison-skip notices (P-lines)
    # still go over FD_TRAP_ACK_W from the claim loop, not from here.
    exit $status
  '"'"' EXIT

  trap '"'"'ring_abort; trap - INT; kill -INT ${BASHPID}'"'"' INT
  trap '"'"'ring_abort; trap - HUP; kill -HUP ${BASHPID}'"'"' HUP
  trap '"'"'trap_status=131; trap - QUIT; kill -QUIT ${BASHPID}'"'"' QUIT
  '
    if (( preempt_mode == 1 )); then
       worker_func_src+='trap "" USR1 TERM
'
    else
       worker_func_src+='trap '"'"'trap_status=143; trap - TERM; kill -TERM ${BASHPID}'"'"' TERM
trap '"'"'trap_status=138; trap - USR1; kill -USR1 ${BASHPID}'"'"' USR1
'
    fi
worker_func_src+='
  {
    local w_alias="$1"
    (( ${5:-0} > 0 )) && w_alias="${1}.r${5}"
    ID="$w_alias"
    RING_NUM_KILLS=0
    RING_POISONED=0
    FRUN_CLAIM_BYTES=0
    REPLY=0
    # W-REL3/R20: per-worker 127 accounting (missing command). A
    # worker whose every batch exited 127 exits 127 itself at EOF
    # so the parent can tell missing-command apart from clean;
    # mixed 127+success exits 0 (transient-127 preserved).
    _fr_w127=0
    _fr_wclaims=0
    '
   [[ "$order_mode" != "realtime" ]] && worker_func_src+='
    # Initialize the output tracking for this specific worker slot
    [[ -n "${fd_out[$RING_WID]:-}" ]] && ring_ack_init "${fd_out[$RING_WID]}"
    '
        ${insert_id_flag:-false} && worker_func_src+='W_BATCH=0
    '
        worker_func_src+='shift 4
    ring_worker inc
    _ring_registered=true
    while ring_claim FRUN_CLAIM_BYTES; do
        if [[ "${RING_POISONED}" == "1" ]]; then
            echo "forkrun [WARN]: Skipping poisoned batch $RING_BATCH_IDX (killed ${RING_NUM_KILLS} times)." >&2
            echo "P:${RING_BATCH_IDX}:${RING_NUM_KILLS}" >&"${FD_TRAP_ACK_W}" 2>/dev/null
        else
            REPLY=$FRUN_CLAIM_BYTES
            if [[ "$REPLY" != "0" ]]; then
                '
        ${insert_id_flag:-false} && worker_func_src+='((W_BATCH++))
                '
        worker_func_src+='(( ++_fr_wclaims )); '"${pCode}"'
            fi
        fi
        '"${ring_ack_str}"' || {
            # A2 hardening: ring_ack alarms internally on pipe failure; the
            # non-zero return here is the worker-side acknowledgement of an
            # infrastructure fault. Exit non-zero so the death-pipe/escrow
            # machinery sees a failed worker (not a clean loop exit), which
            # keeps TRAP_ACK accounting and respawn decisions consistent.
            exit $?
        }

        # Reset variables natively in Bash so C does not have to allocate them
        RING_POISONED=0
        RING_NUM_KILLS=0
        FRUN_CLAIM_BYTES=0
        REPLY=0
    done
    # W-REL3/R20: EOF exit code carries the whole-run verdict.
    # All-claimed-batches-127 (missing command) exits 127
    # so the parent can tell it apart from clean EOF; anything with
    # a success exits 0 (transient-127 preserved); zero-claim idle
    # workers exit 126 — NEITHER success evidence NOR missing
    # evidence (default 28 workers on small inputs leave most idle;
    # their exits must not veto the fatal). 126 never escapes: the
    # parent census maps it to neutral. if-form: -e safe.
    # NOTE: no apostrophes in this block — it lives inside the
    # worker_func_src single-quoted string, where an apostrophe
    # would close the string (parse break at reactor code).
    if (( _fr_wclaims == 0 )); then exit 126; fi
    if (( _fr_wclaims == _fr_w127 )); then exit 127; fi
  } {fd_read}<"/proc/self/fd/'"${ingress_memfd}"'"'
  if ! ${stdin_flag}; then
      worker_func_src+=' 0</dev/null'
  fi
  worker_func_src+=' 1>&${fd1} 2>&${fd2}
) &
P[$3]=$!
W_NODE[$3]=$2
}'

        eval "${worker_func_src}"

        # --- SPAWN LOOP REACTOR ---
        nWorkers=0
        local -a node_workers W_NODE fd_worker_r fd_worker_w P wID_free
        local -a W_INCARN=()
        # W-REL3/R20: EOF-exit census (missing command). Workers that
        # saw only 127s exit 127 at EOF (worker-side, above); clean
        # workers exit 0. All-127-with-no-0 is run-fatal (below).
        local -i _w127eof=0 _w0eof=0

        # W-PY28: trap_ack_pending removed (no trap-ACK grace —
        # recovery is synchronous parent-side). _poll_timer_cmd stays
        # (ring_poll takes the timer positionally) but is never armed.
        local _poll_timer_cmd=""
        # NOTE: `local _ret_val` / `local _fr_signalled` are initialized up
        # at the pidfile readiness write (they must predate it); re-declaring
        # them here would reset trap-recorded signal state. Do not add back.
        local -a POISONED_BATCHES=()
        # G3 restart state: declared (not initialized) here — values are set
        # once at DPL launch; re-initializing here would erase them.
        # W-REL5-A9: one-shot latch for the 254 diagnostic below.
        local _fr_e2big_warned=false

        for ((i=0; i<FORKRUN_NUM_NODES; i++)); do node_workers[i]=0; done
        node_worker_max=$(( nWorkersMax / FORKRUN_NUM_NODES ))
        (( node_worker_max < 1 )) && node_worker_max=1

        fd_spawn_arg="$fd_spawn_r"

        for (( nn=0; nn<($nWorkersMax+FORKRUN_NUM_NODES); nn++)); do
            wID_free[$nn]=''
        done

        # W-REL5-D (D-SEGFIX): flatten fd watch-arrays to "id:fd" pair
        # lists for ring_poll. The engine must NEVER walk bash ARRAY
        # structs (head moved 24->16 in 5.1->5.2; a new-header build
        # reading old bash faults at NULL+0x11 on the first poll) and
        # subscripted find_variable("name[i]") resolves NULL on every
        # version, so the shell expands indices itself ("${!arr[@]}" is
        # ascending and version-proof) and the engine parses pairs.
        # Rebuilt every reactor iteration: membership changes only at
        # SPAWN/DEATH branches, but rebuild-always cannot desync (the
        # loop is event-driven; a handful of entries; microseconds).
        # The (( )) guards keep empty arrays safe under `set -u`/4.4.
        local _fr_scan_list="" _fr_work_list="" _fr_indexer_list="" _fr_ingest_list=""
        _fr_build_poll_lists() {
            local _fr_k
            _fr_scan_list=""
            if (( ${#fd_scan_death_r[@]} > 0 )); then
                for _fr_k in "${!fd_scan_death_r[@]}"; do
                    _fr_scan_list+="$_fr_k:${fd_scan_death_r[$_fr_k]} "
                done
            fi
            _fr_work_list=""
            if (( ${#fd_worker_r[@]} > 0 )); then
                for _fr_k in "${!fd_worker_r[@]}"; do
                    _fr_work_list+="$_fr_k:${fd_worker_r[$_fr_k]} "
                done
            fi
            _fr_indexer_list=""
            if (( ${#fd_indexer_death_r[@]} > 0 )); then
                for _fr_k in "${!fd_indexer_death_r[@]}"; do
                    _fr_indexer_list+="$_fr_k:${fd_indexer_death_r[$_fr_k]} "
                done
            fi
            _fr_ingest_list=""
            if [[ -n "${fd_ingest_death_r:-}" ]]; then
                _fr_ingest_list+="0:${fd_ingest_death_r} "
            fi
            return 0
        }

        while _fr_build_poll_lists; ring_poll "$fd_spawn_arg" "$_fr_scan_list" "$_fr_work_list" "$_poll_timer_cmd" "$fd_trap_ack_r" "$_fr_indexer_list" "$_fr_ingest_list"; do
            _poll_timer_cmd=""

            # v3.5.0: external signal observed → treat as ABORT with the
            # signal's exit code (set in _ret_val by the recorder above).
            if [[ -n "$_fr_signalled" ]]; then
                POLL_EVENT="ABORT"
            fi

            case "$POLL_EVENT" in
                IGNORE) ;;
                ABORT)
                    local _abort_reason=0
                    ring_abort_reason _abort_reason 2>/dev/null
                    if [[ -n "$_fr_signalled" ]]; then
                        # A trapped external signal takes precedence: the user
                        # asked for a checkpoint-and-freeze. Never let a
                        # concurrent SIGPIPE-class (reason 1) abort turn this
                        # into a silent clean exit 0 with no checkpoint.
                        NORMAL_EXIT_FLAG=false
                    elif (( _abort_reason == 1 )); then
                        NORMAL_EXIT_FLAG=true
                        _ret_val=0
                    else
                        NORMAL_EXIT_FLAG=false
                        (( _ret_val == 0 )) && _ret_val=1
                    fi
                    break
                    ;;
                # W-PY28: TIMEOUT arm removed. The 3s trap-ACK grace
                # period no longer exists — deaths recover
                # synchronously via ring_recover_worker in
                # WORKER_DEATH, so no timer is ever armed
                # (_poll_timer_cmd stays empty) and no TIMEOUT event
                # can arrive here.
                TRAP_ACK)
                    # W-PY28: poison-skip notices only. Worker-death
                    # confirmations ("$wID" lines) are no longer sent
                    # (cleanup-only EXIT trap) and the trap-ACK grace
                    # is gone — recovery is parent-side via
                    # ring_recover_worker, so there is nothing to
                    # balance here. Non-P lines are ignored.
                    if [[ "$POLL_ARG1" == P:* ]]; then
                        local p_data="${POLL_ARG1#P:}"
                        POISONED_BATCHES+=("Index ${p_data%:*} (failed ${p_data##*:} times)")
                        continue
                    fi
                    ;;
                SPAWN)
                    spawn_count=$POLL_ARG1
                    node_idx=$POLL_ARG2

                    # TOTAL WORKER CAP: Cap total workers across all nodes at
                    # nWorkersMax. Without this, -j N with N < NUM_NODES spawns
                    # NUM_NODES workers (per-node max 1 × NUM_NODES), violating
                    # the user's -j N request. E.g., -j 1 on 4 nodes → 4 workers.
                    if (( nWorkers >= nWorkersMax )); then
                        continue
                    fi
                    if (( spawn_count > nWorkersMax - nWorkers )); then
                        spawn_count=$(( nWorkersMax - nWorkers ))
                    fi

                    target=$(( node_workers[node_idx] + spawn_count ))
                    (( target > node_worker_max )) && target=$node_worker_max

                    for (( ; node_workers[node_idx] < target; node_workers[node_idx]++ )); do
                        for wID in "${!wID_free[@]}"; do break; done
                        unset 'wID_free[$wID]'

                        ring_pipe fd_worker_r[$wID] fd_worker_w[$wID]
                        spawn_worker "$wID" "$node_idx" "$wID" "${fd_trap_ack_w}" "${W_INCARN[$wID]:-0}"
                        exec {fd_worker_w[$wID]}>&-
                        ((nWorkers++))
                    done
                    ;;
                WORKER_DEATH)
                    wID=$POLL_ARG1
                    wait "${P[$wID]}" 2>/dev/null
                    status=$?

                    # W-REL5-A9: 254 is the payload-exec failure code
                    # (posix_spawnp failed: E2BIG, Argument list too
                    # long, when a single record exceeds the 128 KiB
                    # MAX_ARG_STRLEN ceiling; a splice-path 254 is an
                    # infrastructure failure). It used to ride the
                    # generic retry path and surface only as poisoned.
                    # Name it once, loudly; retries still poison as before.
                    if (( status == 254 )) && ! ${_fr_e2big_warned:-false}; then
                        _fr_e2big_warned=true
                        echo "forkrun [ERROR]: worker $wID exited 254 (payload exec failed: posix_spawnp E2BIG, Argument list too long, when a record exceeds the 128 KiB per-record ceiling MAX_ARG_STRLEN; split records or use -b chunking. A splice-path 254 is an infrastructure failure and is retried, then poisoned, as before)." >&2
                    fi

                    exec {fd_worker_r[$wID]}<&-
                    unset 'fd_worker_r[$wID]' 'fd_worker_w[$wID]' 'P[$wID]'

                    node_idx=${W_NODE[$wID]:-0}
                    unset 'W_NODE[$wID]'

                    (( node_workers[node_idx]-- ))
                    # Decrement total live worker count so the SPAWN cap
                    # tracks live workers, not cumulative spawn events.
                    (( nWorkers-- ))

                    # W-PY29: universal parent-side recovery for ALL
                    # deaths INCLUDING exit 0. The dead worker's
                    # WorkerTxn record (IDLE → CLAIMING → CLAIMED →
                    # COMMITTING → IDLE) tells us exactly what was in
                    # flight — one path for payload errors, graceful
                    # exits, SIGSEGV, SIGKILL, and OOM alike. The C
                    # state machine is the sole classification
                    # authority (IDLE + exit 0 → NORMAL_EXIT/free;
                    # CLAIMED + exit 0 → FATAL/worker bug). No
                    # trap-ACK wait, no 3s grace.
                    ring_recover_worker "$wID" \
                        "${W_INCARN[$wID]:-0}" \
                        "${fd_out[$wID]:-}" \
                        "$status"
                    _recover_rc=$?
                    case "$_recover_rc" in
                        0|1|3)  # RECOVERED / NO_BATCH / ALREADY_DONE
                            _respawn_wid=$wID
                            ;;
                        2)  # NORMAL_EXIT — EOF drain or teardown error
                            wID_free[$wID]=''
                            _respawn_wid=
                            # W-REL3/R20: census the EOF exit code —
                            # 127 here means the worker's every batch
                            # was 127 (missing command); 0 is clean;
                            # 126 is idle (saw nothing: neutral).
                            if (( status == 127 )); then
                                (( ++_w127eof ))
                            elif (( status == 0 )); then
                                (( ++_w0eof ))
                            fi
                            ;;
                        4)  # RACE_DETECTED — CLAIMING/COMMITTING death
                            echo "forkrun [FATAL]: Worker $wID died mid-transaction (race window); batch unattributable. Aborting." >&2
                            ring_abort
                            NORMAL_EXIT_FLAG=false
                            _ret_val=1
                            break
                            ;;
                        *)  # 5 FATAL (or unexpected) — abort
                            echo "forkrun [FATAL]: Worker $wID recovery failed (rc=$_recover_rc). Aborting." >&2
                            ring_abort
                            NORMAL_EXIT_FLAG=false
                            _ret_val=1
                            break
                            ;;
                    esac

                    if [[ -n "${_respawn_wid:-}" ]]; then
                        (( W_INCARN[$wID]++ ))
                        # Respawn replacement worker
                        ring_pipe fd_worker_r[$wID] fd_worker_w[$wID]
                        spawn_worker "$wID" "$node_idx" "$wID" "${fd_trap_ack_w}" "${W_INCARN[$wID]}"
                        exec {fd_worker_w[$wID]}>&-
                        ((nWorkers++))
                        (( node_workers[node_idx]++ ))
                        unset _respawn_wid
                    fi
                    ;;
                SCAN_DEATH)
                    sID=$POLL_ARG1
                    wait "${SCANNER_P[$sID]}" 2>/dev/null
                    status=$?

                    if (( status != 0 )); then
                        echo "forkrun [FATAL]: Scanner $sID exited with error status $status. Aborting to prevent data loss." >&2
                        ring_abort
                        NORMAL_EXIT_FLAG=false
                        _ret_val=1
                    fi

                    exec {fd_scan_death_r[$sID]}<&-
                    unset 'fd_scan_death_r[$sID]' 'SCANNER_P[$sID]'
                    ;;
                INDEXER_DEATH)
                    # Preconditions gate (v1.3 §2.0): kernel-observed indexer
                    # death (SIGKILL/OOM runs no exit code, so || ring_abort
                    # and traps structurally cannot fire — POLLHUP is the
                    # only observable). POLLHUP fires on ANY death, including
                    # clean EOF shutdown — so wait for the exit status exactly
                    # like SCAN_DEATH: status 0 = normal end-of-stream drain,
                    # close the fd, drop the slot, continue.
                    # DEATH-CLASS FIDELITY (D6): a non-zero status means an
                    # UNEXPECTED death ONLY when no pipeline abort is already
                    # in flight. ring_indexer_numa returns EXECUTION_FAILURE
                    # whenever its loop observes the fire alarm, so on ANY
                    # abort (clean reason-1 SIGPIPE, fault, or trapped-signal
                    # shutdown) every indexer exits 1 via its own EXPECTED
                    # emergency path. Classifying that as a death prints a
                    # spurious FATAL on every clean early-exit and clobbers
                    # SLURM exit codes (143 -> 1). ring_abort_reason returns
                    # 0 when the alarm is unset; the reason check MUST run
                    # before this handler's own ring_abort call.
                    sID=$POLL_ARG1
                    if [[ -n "${INDEXER_P[$sID]:-}" ]]; then
                        wait "${INDEXER_P[$sID]}" 2>/dev/null
                        status=$?
                    else
                        status=0
                    fi

                    exec {fd_indexer_death_r[$sID]}<&-
                    unset 'fd_indexer_death_r[$sID]' 'INDEXER_P[$sID]'

                    if (( status != 0 )); then
                        _idx_reason=0
                        ring_abort_reason _idx_reason 2>/dev/null
                        if (( _idx_reason == 0 )); then
                            echo "forkrun [FATAL]: Indexer $sID died unexpectedly (status $status). Aborting to prevent data loss." >&2
                            ring_abort
                            NORMAL_EXIT_FLAG=false
                            _ret_val=1
                        fi
                        # _idx_reason != 0: the pipeline is already aborting.
                        # The indexer's non-zero exit is its EXPECTED
                        # emergency_abort path (ring_indexer_numa returns
                        # EXECUTION_FAILURE when it observes the alarm), not
                        # an independent death — see the D6 note above.
                    fi
                    ;;
                INGEST_DEATH)
                    # Parity-1: kernel-observed ingest death (SIGKILL/OOM runs
                    # no exit code and no || ring_abort — POLLHUP is the only
                    # observable, exactly as INDEXER_DEATH). This arm is the
                    # SINGLE authoritative ingest classification site: reap,
                    # drop the slot, then (status != 0 only) consult the
                    # abort reason BEFORE any new ring_abort (D6 ordering).
                    # status 0 = clean completion (drop, downstream EOF/drain
                    # unchanged) OR graceful failure masked to 0 by the
                    # subshell's || ring_abort (abort already in flight; the
                    # reactor's next ABORT event performs shutdown) — either
                    # way no second fatal here. Non-zero with reason 0 =
                    # unexpected death: ring_abort -> checkpoint + non-zero.
                    # Non-zero with reason != 0 = expected emergency-path
                    # exit during an in-flight abort: excused, drop, continue.
                    if [[ -n "${INGEST_P:-}" ]]; then
                        wait "${INGEST_P}" 2>/dev/null
                        status=$?
                    else
                        status=0
                    fi

                    if [[ -n "${fd_ingest_death_r:-}" ]]; then
                        exec {fd_ingest_death_r}<&-
                    fi
                    unset 'fd_ingest_death_r' 'fd_ingest_death_w' 'INGEST_P'

                    # Test-only frontier capture (G1): read-only snapshot after
                    # reap, before classification. Never alters the decision
                    # below; disabled unless the test env var is set.
                    if [[ -n "${FORKRUN_TEST_DPL_FRONTIER_OUTFILE:-}" ]]; then
                        ring_dpl_frontier > "$FORKRUN_TEST_DPL_FRONTIER_OUTFILE" 2>/dev/null
                        echo "rc=$?" >> "$FORKRUN_TEST_DPL_FRONTIER_OUTFILE"
                        echo "capture=handler" >> "$FORKRUN_TEST_DPL_FRONTIER_OUTFILE"
                    fi

                    # G3-closure attestation: read the entry-emitted launch
                    # record (post-reap; no writer remains). DPL_LAUNCHED in
                    # the parent is set ONLY from a valid attestation.
                    _ing_attest="$(ring_dpl_launch 2>/dev/null)"
                    if [[ "$_ing_attest" == *"valid=1"* ]]; then
                        _ing_afdinfd="${_ing_attest##*infd=}"; _ing_afdinfd="${_ing_afdinfd%% *}"
                        _ing_afdoutfd="${_ing_attest##*outfd=}"; _ing_afdoutfd="${_ing_afdoutfd%% *}"
                        _ing_agn="${_ing_attest##*global_nodes=}"; _ing_agn="${_ing_agn%% *}"
                        _ing_aq="${_ing_attest##*q=}"; _ing_aq="${_ing_aq%% *}"
                        _ing_amask="${_ing_attest##*mask=}"; _ing_amask="${_ing_amask%% *}"
                        # R5-10: complete attestation validation -- mode,
                        # placement, transfer variant, and base must all
                        # match the requested configuration. Missing
                        # fields (pre-R5-09 blob) extract empty and fail
                        # closed via the exact comparisons below.
                        _ing_amode="${_ing_attest##*mode=}"; _ing_amode="${_ing_amode%% *}"
                        _ing_aplace="${_ing_attest##*placement=}"; _ing_aplace="${_ing_aplace%% *}"
                        _ing_azc=""; _ing_asb=""
                        [[ "$_ing_attest" == *"zero_copy="* ]] && { _ing_azc="${_ing_attest##*zero_copy=}"; _ing_azc="${_ing_azc%% *}"; }
                        [[ "$_ing_attest" == *"src_base="* ]] && { _ing_asb="${_ing_attest##*src_base=}"; _ing_asb="${_ing_asb%% *}"; }
                        _ing_exp_place="numa-aware"; [[ "${DPL_NUMA_BLIND:-0}" == 1 ]] && _ing_exp_place="numa-blind"
                        _ing_exp_zc=0; [[ "${DPL_ZERO_COPY:-0}" == 1 ]] && _ing_exp_zc=1
                        [[ "${DPL_PREAD:-0}" == 1 ]] && _ing_exp_zc=2
                        # Gauntlet (#2): compare attested Q and mask against
                        # the REQUESTED configuration (captured at launch),
                        # never adopt-then-compare. Requested mask empty
                        # means "all global nodes".
                        _ing_req_mask="${DPL_REQ_NODES:-}"
                        if [[ -z "$_ing_req_mask" ]]; then
                            _ing_req_mask="$(seq -s, 0 $((FORKRUN_NUM_NODES - 1)) 2>/dev/null)"
                        fi
                        _ing_q_ok=0
                        if [[ -n "$_ing_aq" && "$_ing_aq" == "${DPL_REQ_Q:-}" ]]; then
                            _ing_q_ok=1
                        elif [[ -n "$_ing_aq" && -n "${DPL_REQ_Q:-}" ]] && (( _ing_aq < DPL_REQ_Q && _ing_aq % 4194303 == 0 )); then
                            _ing_q_ok=1   # production-parity Q clamp (dry-run fix)
                        fi
                        _ing_mask_ok=0
                        _ing_req_sorted="$(echo "$_ing_req_mask" | tr ',' '\n' | sort -n | paste -sd,)"
                        _ing_att_sorted="$(echo "$_ing_amask" | tr ',' '\n' | sort -n | paste -sd,)"
                        if [[ -n "$_ing_amask" && "$_ing_att_sorted" == "$_ing_req_sorted" ]]; then
                            _ing_mask_ok=1
                        fi
                        if [[ "$_ing_afdinfd" == "$fd0" && "$_ing_afdoutfd" == "$fd_write" \
                            && "$_ing_agn" == "$FORKRUN_NUM_NODES" && -n "$_ing_aq" && -n "$_ing_amask" \
                            && "$_ing_amode" == "distributed-pwrite-lazy" \
                            && "$_ing_aplace" == "$_ing_exp_place" \
                            && "$_ing_azc" == "$_ing_exp_zc" && "$_ing_asb" == "0" ]] \
                            && (( _ing_q_ok == 1 && _ing_mask_ok == 1 )); then
                            DPL_LAUNCHED=1
                            DPL_NODES_CSV="$_ing_amask"
                            DPL_Q="$_ing_aq"
                        fi
                    fi
                    if [[ -n "${FORKRUN_TEST_DPL_CLASSIFY_TRACE:-}" ]]; then
                        echo "classify attest=${_ing_attest} launched=${DPL_LAUNCHED:-0} att=${DPL_RESTART_ATTEMPTED:-0}" >> "$FORKRUN_TEST_DPL_CLASSIFY_TRACE" 2>/dev/null || true
                    fi

                    # G3 clean-exit EOF validation (DPL only): status 0 with
                    # no abort in flight must prove a committed sentinel.
                    _ing_launched=0
                    if (( status == 0 )) && [[ "${DPL_REQUESTED:-0}" == 1 ]]; then
                        _ing_reason=0
                        ring_abort_reason _ing_reason 2>/dev/null
                        if (( _ing_reason == 0 )) && [[ "${DPL_LAUNCHED:-0}" != 1 ]]; then
                            # Gauntlet (#1): DPL was REQUESTED but the launch
                            # attestation is missing/mismatched on a clean
                            # exit. Fail-open (old behaviour) silently waived
                            # the EOF check -- treat it as the fatal it is.
                            echo "forkrun [FATAL]: DPL ingest exited cleanly but launch attestation did not validate against the request. Aborting to prevent data loss." >&2
                            ring_abort
                            NORMAL_EXIT_FLAG=false
                            _ret_val=1
                        elif (( _ing_reason == 0 )); then
                            _ing_frontier="$(ring_dpl_frontier 2>/dev/null)"
                            _ing_eofv="${_ing_frontier##*eof_idx=}"; _ing_eofv="${_ing_eofv%% *}"
                            _ing_qv="${_ing_frontier##*queue_items=}"; _ing_qv="${_ing_qv%% *}"
                            if [[ "$_ing_frontier" != *"sentinel=1"* ]] \
                                || [[ "$_ing_eofv" == "none" || -z "$_ing_eofv" ]] \
                                || [[ "$_ing_eofv" != "$_ing_qv" ]]; then
                                echo "forkrun [FATAL]: DPL ingest exited cleanly without committed EOF. Aborting to prevent data loss." >&2
                                ring_abort
                                NORMAL_EXIT_FLAG=false
                                _ret_val=1
                            fi
                        fi
                    fi

                    if (( status != 0 )); then
                        # Test-only classification sync (G3-closure B): when
                        # the trace env is set, hold here until the test
                        # releases via "$TRACE.release" (bounded 10s). Lets
                        # the test publish a real abort between reap and the
                        # authoritative reason check. Decision-neutral.
                        if [[ -n "${FORKRUN_TEST_DPL_CLASSIFY_TRACE:-}" ]]; then
                            _ing_sync=0
                            while [[ ! -e "${FORKRUN_TEST_DPL_CLASSIFY_TRACE}.release" ]] && (( _ing_sync < 5000 )); do
                                sleep 0.002; (( _ing_sync++ ))
                            done
                        fi
                        _ing_reason=0
                        ring_abort_reason _ing_reason 2>/dev/null
                        if [[ -n "${FORKRUN_TEST_DPL_CLASSIFY_TRACE:-}" ]]; then
                            echo "classify status=$status reason=$_ing_reason att_before=${DPL_RESTART_ATTEMPTED:-0} launched=${DPL_LAUNCHED:-0} branch=$([[ $_ing_reason != 0 ]] && echo ABORT_ALREADY_ACTIVE || echo CHECK_RESTART)" >> "$FORKRUN_TEST_DPL_CLASSIFY_TRACE" 2>/dev/null || true
                        fi
                        if (( _ing_reason == 0 )); then
                            # G3 one-attempt restart (eligible DPL regular
                            # file only). Attempt consumed BEFORE launch;
                            # any failure below falls through to abort.
                            if [[ "${DPL_LAUNCHED:-0}" == 1 && "${DPL_RESTART_ATTEMPTED:-0}" == 0 && -n "${DPL_IDENT:-}" ]]; then
                                _ing_ident_now="$(ring_dpl_source_identity ${fd0} revalidate 2>/dev/null)"
                                _ing_reason=0
                                ring_abort_reason _ing_reason 2>/dev/null
                                if [[ "$_ing_ident_now" == "DPL_SOURCE_IDENTITY_V1 eligible=1 ident=${DPL_IDENT}" ]] && (( _ing_reason == 0 )); then
                                    DPL_RESTART_ATTEMPTED=1
                                    if ring_pipe fd_ingest_death_r fd_ingest_death_w; then
                                        dpl_blind_tok=""; [[ "${DPL_NUMA_BLIND:-0}" == 1 ]] && dpl_blind_tok="numa-blind-v1"
                                        dpl_zc_tok=""; [[ "${DPL_PREAD:-0}" == 1 ]] && dpl_zc_tok="pread-v1"; [[ "${DPL_ZERO_COPY:-0}" == 1 ]] && dpl_zc_tok="zero-copy-v1"
                                        ( exec {fd_ingest_death_r}<&- {fd_trap_ack_w}>&-; unset FR_DIST_CRASH_AT; builtin ring_numa_ingest_distributed_pwrite_lazy ${fd0} ${fd_write} $FORKRUN_NUM_NODES "distributed-pwrite-lazy" "$DPL_NODES_CSV" "$DPL_Q" "attach-v1" "$DPL_IDENT" $dpl_blind_tok $dpl_zc_tok || ring_abort ) &
                                        INGEST_P=$!
                                        exec {fd_ingest_death_w}>&-
                                        _ing_launched=1
                                        if [[ -n "${FORKRUN_TEST_INGEST_PIDFILE:-}" ]]; then
                                            echo "$INGEST_P" >> "$FORKRUN_TEST_INGEST_PIDFILE"
                                        fi
                                        if [[ -n "${FORKRUN_TEST_DPL_FRONTIER_OUTFILE:-}" ]]; then
                                            echo "attach_pid=$INGEST_P" >> "$FORKRUN_TEST_DPL_FRONTIER_OUTFILE.attach"
                                        fi
                                    fi
                                fi
                            fi
                            if (( _ing_launched == 0 )); then
                                echo "forkrun [FATAL]: Ingest died unexpectedly (status $status). Aborting to prevent data loss." >&2
                                ring_abort
                                NORMAL_EXIT_FLAG=false
                                _ret_val=1
                            fi
                        fi
                        # _ing_reason != 0: abort already in flight — the
                        # ingest exit is its expected emergency path, not an
                        # independent death (D6, same rule as INDEXER_DEATH).
                    fi
                    ;;
                EOF)
                    if [[ "$fd_spawn_arg" == "-1" ]]; then
                        # Spawn pipe already EOF'd and another watched fd is
                        # persistently signaling (trap-ack HUP) — nothing
                        # left to wait for. Exit the reactor.
                        break
                    fi
                    fd_spawn_arg="-1"
                    ;;
            esac
        done
        : "${NORMAL_EXIT_FLAG:=true}"

        ${verbose_flag} && printf '\nSPAWNED %s workers\n' "${nWorkers}" >&2

        # --- SHUTDOWN ---
        exec {fd_spawn_r}<&- {fd_fallow_w}>&- {fd_trap_ack_r}<&- {fd_trap_ack_w}>&-
        [[ "${order_mode}" == "realtime" ]] || exec {fd_order_w}>&-

        # Test-only frontier capture fallback (G1): on clean completion the
        # reactor can exit via core-fd exhaustion before the (non-core)
        # INGEST_DEATH event is ever delivered, so the handler-site capture
        # may not have run. By reactor exit, ingest publication is final
        # (scanners cannot have exited pre-sentinel) and no publisher can
        # still commit — the accessor precondition holds. Guarded by the
        # same test env var; skipped if the handler already captured.
        if [[ -n "${FORKRUN_TEST_DPL_FRONTIER_OUTFILE:-}" && ! -s "$FORKRUN_TEST_DPL_FRONTIER_OUTFILE" ]]; then
            ring_dpl_frontier > "$FORKRUN_TEST_DPL_FRONTIER_OUTFILE" 2>/dev/null
            echo "rc=$?" >> "$FORKRUN_TEST_DPL_FRONTIER_OUTFILE"
        fi

        # Global reap: covers SCANNER_P and any INDEXER_P slots that outlive
        # the reactor (see the INDEXER_DEATH drain note — drain events are
        # best-effort, this wait is the authoritative reaper).
        # Drain-safety invariant: an indexer crash in the post-reactor
        # window is shutdown-only, never data loss — scanners cannot exit
        # before ingest published EOF (every chunk + sentinel) AND every
        # chunk any scanner claimed got its actual_end, which only the
        # indexers publish. By reactor-exit time all data-relevant indexer
        # work is done; do NOT wire per-slot teardown for this window.
        wait

        { ${stats_flag} || ${verbose_flag}; } && (( FORKRUN_NUM_NODES > 1 )) && ring_numa_stats

        if (( ${#POISONED_BATCHES[@]} > 0 )); then
            echo -e "\n=================================================================" >&2
            echo "forkrun [ERROR]: POISONED BATCH SUMMARY" >&2
            echo "=================================================================" >&2
            echo "The pipeline completed, but ${#POISONED_BATCHES[@]} batch(es) failed repeatedly" >&2
            echo "and were permanently skipped:" >&2
            for b in "${POISONED_BATCHES[@]}"; do
                echo "  - Batch $b" >&2
            done
            echo "=================================================================" >&2

            # If we were going to exit 0, change it to exit 3 to signal data loss
            (( _ret_val == 0 )) && _ret_val=3
        fi

        # W-REL3/R20: all-workers-127 is run-fatal (missing command):
        # 127-exits with zero 0-exits means no batch succeeded
        # anywhere (empty input has no 127s — stays clean; mixed
        # 127+success stays poison-class per W-PY13 transient-127).
        # Only upgrades a would-be-0 exit; never masks a real one.
        if (( ${_w127eof:-0} > 0 && ${_w0eof:-0} == 0 )) && (( ${_ret_val:-0} == 0 )); then
            echo "forkrun [ERROR]: command not found — all workers exited 127 with zero successful batches (see 'command not found' above; check the command exists on PATH)." >&2
            _ret_val=127
        fi

        exec {fd_write}>&- {fd_scan}>&- {ingress_memfd}>&-

    } {fd_write}>"/proc/${BASHPID}/fd/${ingress_memfd}" {fd_scan}<"/proc/${BASHPID}/fd/${ingress_memfd}" {fd0}<&0 {fd1}>&1 {fd2}>&2
    return ${_ret_val:-0}
  ) {fd00}<&0 {fd11}>&1 {fd22}>&2
}

# ==============================================================================
# BASH AUTO-COMPLETION FOR FRUN
# ==============================================================================
_frun_complete() {
    local cur prev opts
    COMPREPLY=()
    cur="${COMP_WORDS[COMP_CWORD]}"
    prev="${COMP_WORDS[COMP_CWORD-1]}"

    # V3 Supported Flags
    opts="-k --keep-order --ordered -u --unbuffered --realtime --buffered --atomic \
          -U --unsafe +U --safe -s --stdin +s --no-stdin -v --verbose +v --no-verbose \
          -z --null -N --dry-run -i --insert -I --insert-id -n --limit -L --exact-lines \
          -E --retry-nonzero-exit +E --no-retry-nonzero-exit \
          -l --lines --batchsize -b --bytes -j -P --workers -t --timeout --nodes --numa \
          -o --order -d --delim --delimiter -h --help --usage --halt \
          --resume --checkpoint-file --tui --version --dpl-numa-blind --dpl-zero-copy --dpl-pread"

    # File completion for --resume and --checkpoint-file
    if [[ ${prev} == --resume || ${prev} == --checkpoint-file ]]; then
        COMPREPLY=( $(compgen -f -- "${cur}") )
        return 0
    fi

    # If the user is currently typing a flag
    if [[ ${cur} == -* ]] ; then
        COMPREPLY=( $(compgen -W "${opts}" -- "${cur}") )
        return 0
    fi

    # If the user is typing the command to parallelize
    if [[ ${prev} == frun || ${prev} == -* ]]; then
        COMPREPLY=( $(compgen -c -- "${cur}") )
        return 0
    fi
}
complete -F _frun_complete frun


# ==============================================================================
# AUTO-BOOTSTRAP FOR FRUN LOADABLES
# ==============================================================================
_forkrun_bootstrap_setup() {
## HELPER FUNCTION TO LOAD THE RING LOADABLES USED BY FORKRUN

# Define helper functions used by _forkrun_bootstrap_setup
_forkrun_get_arch() {

    local ARCH0="$1"

    # W-REL5-E10: single source for the supported-arch list. The
    # error string below prints this variable (never a retyped
    # literal), and the b64[] keys populated by CI (matrix in
    # .github/workflows/forkrun_release.yml, `-`→`_` normalized
    # by ring_loadables/update_frun_base64.bash) must name the
    # same set — edit here, not the copies.
    local _supported_arches='x86_64 aarch64 riscv64 s390x ppc64le'

    : "${ARCH0:=$(uname -m)}"

    case "$ARCH0" in
    x86_64[-_]v[2-4])
        ARCH="${ARCH0//-v/_v}"
        ;;
    x86_64)
        if grep -qE '( avx512[cdbwdqvlf].*){5}' </proc/cpuinfo; then
            ARCH='x86_64_v4'
        elif grep -qF 'avx2' </proc/cpuinfo; then
            ARCH='x86_64_v3'
        else
            ARCH='x86_64_v2'
        fi
        ;;
    aarch64|riscv64|s390x|ppc64le)
        ARCH="$ARCH0"
        ;;
    *)
        printf '\nINVALID / UNSUPPORTED ARCH!\nSUPPORTED ARCH: %s\n\n' "$_supported_arches" >&2
        return 1
        ;;
    esac
    return 0
}



_forkrun_base64_to_file() {
    local b b0 b1 k kk fd0 fd1 out0 out outC outN outF outB outFile nnSum nnSum_md5 nnSum_sha256 noVerifyFlag doneFlag IFS extglobState legacyFlag noCompressFlag
    local -a compressV compressI outA
    #local LC_ALL=C
    local extglobState

    {

    # parse options
    [[ "${extglobState}" == '-'[su] ]] || {
        if shopt extglob &>/dev/null; then
            extglobState='-s'
        else
            extglobState='-u'
        fi
    }
    shopt -s extglob

    if [[ "${1}" == '--force' ]]; then
        noVerifyFlag=true
        shift 1
    else
        noVerifyFlag=false
    fi

    [[ -t 0 ]] && {
        printf '\nERROR: pass the base64-encoded sequence on stdin. ABORTING.\n'  >&2
        return 1
    }

    # determine if we are outputting to stout or to a file
    exec {fd0}<&0
    if (( $# > 0 )); then
        # W-BASHCOMPAT-BC2: rm failure must not kill -e shells. On a
        # live memfd target (/proc/self/fd/N) rm dies EPERM with rc=1
        # as the FINAL command — non-exempt under errexit. The `:`
        # truncate below owns freshness, so a failed rm is benign.
        [[ -f "$1" ]] && { \rm -f "$1" &>/dev/null || true; }
        outFile="$1"
        : >"${outFile}"
    else
        outFile=/proc/${BASHPID}/fd/1
    fi
    exec {fd1}>"${outFile}"

    # read dataheader and data
    read -r -d $'\034' -u "${fd0}" out0
    read -r -d $'\035' -u "${fd0}" out
    if [[ -z ${out} ]]; then
        # first char of data section was $'\035' --> using standard base64(+gzip)
        legacyFlag=false
        read -r -d $'\036' -u "${fd0}" out
        if [[ -z ${out} ]]; then
            # second char of data section was $'\036' --> payload was gzip compressed
            # W-BASHCOMPAT-BC2: EOF-with-data is the NORMAL terminator
            # here (the shipped payload carries no trailing NUL), so a
            # bare `read` returns 1 on valid input and -e shells die.
            # Succeed when bytes arrived; stay fail-closed on empty.
            read -r -d $'' -u "${fd0}" out || [[ -n ${out} ]]
            noCompressFlag=false
        else
            noCompressFlag=true
        fi
    else
        legacyFlag=true
    fi

    exec {fd0}>&-

    if [[ -z ${out} ]]; then
        # if data header is missing then the base64 may have been made with standard base64 decoding. attempt to work with this.
        out="${out0}"
        grep -F '+' <<<"${out}" | grep -qF '/' && { base64 -d <<<"${out}" >&$fd1; return; }
        noVerifyFlag=true
        outN=0
        outF=''
        nnSum=0
    else
        # parse the data header to get various parameters
        {
            read -r outN outB
            read -r nnSum_md5
            read -r nnSum_sha256
            ${legacyFlag} && mapfile -t compressV

        } <<<"${out0}"

        # determine checksum to use. prefer sha256
        if type -p sha256sum &>/dev/null; then
            nnSum="${nnSum_sha256}"
        elif type -p md5sum &>/dev/null; then
            nnSum="${nnSum_md5}"
        else
            noVerifyFlag=true
        fi


        # restore full base64 sequence
        ${legacyFlag} && (( ${#compressV[@]} > 0 )) && {
            compressI=('~' '`' '!' '#' '$' '%' '^' '&' '*' '(' ')' '-' '+' '=' '{' '[' '}' ']' ':' ';' '<' ',' '>' '.' '?' '/' '|')

            for (( kk=${#compressV[@]}-1; kk>=0; kk-- )); do
                out="${out//"${compressI[$kk]}"/"${compressV[$kk]}"}"
            done
        }
    fi

    if ${legacyFlag}; then

    # recreate binary from base64 sequence
    # this generates outF which is a string that contains the hex values formatted like: \x00\xFF\x9A\x...'
    # printf '%b' then will write out the binary data using that string
    while read -r -N 4 b0; do
        b0="${b0%%*([^0-9a-zA-Z@_])$'\n'}"

        [[ ${b0} ]] || break
        (( b1 = 64#0${b0}))

        printf -v b '%06X' "${b1}"          # always generate full 6 hex digits first

        (( outN < 6 )) && b="${b:0:$outN}"  # then slice only if it's the final group

        (( outN = outN - ${#b} ))           # subtract actual hex digits used
        printf -v outC '\\x%s' ${b:0:2} ${b:2:2} ${b:4:2}
        printf -v outC '%s' "${outC%%*(\\x)}"
        outF+="${outC}"

        ((outN <= 0 )) && break
    done <<<"${out}"

    printf '%b' "${outF}" >&"${fd1}"

    elif ${noCompressFlag}; then
        # using standard base64, no compression
        base64 -d <<<"${out}" >&"${fd1}"

    else
        # using standard base64 + gzip compression
        base64 -d <<<"${out}" | gzip -d -c >&"${fd1}"
    fi

    exec {fd1}>&-

    # verify output file and make it executable
    if [[ ${outFile} ]] && [[ -f "${outFile}" ]]; then
        chmod +x "${outFile}"
        (( outB > 0 )) && type -p truncate &>/dev/null && truncate --size="${outB}" "${outFile}"
        ${noVerifyFlag} || [[ "${nnSum}" == '0' ]] || { nnSumF="$("${nnSum%%\:*}" "${outFile}")"; nnSumF="${nnSumF%% *}"; grep -qF "${nnSum#*\:}" <<<"${nnSumF}" || { printf '\n\nWARNING FOR EXTRACTED LOADABLE:\n"%s"\n\nCHECKSUM DOES NOT MATCH EXPECTED VALUE!!!\nDO NOT CONTINUE UNLESS THIS WAS EXPECTED!!!\n\nEXPECTED: %s\nGOT: %s\n\nTHIS CODE WILL NOW REMOVE THE EXTRACTED .SO FILE AND ABORT\nTO FORCE KEEPING THE [POTENTIALLY CORRUPT] .SO FILE, RE-RUN THIS CODE WITH THE "--force" FLAG'  "${outFile:-\(STDOUT\)}" "${nnSum}" "${nnSumF}" >&2; ( read -r -u ${fd_sleep} -t 2 ) {fd_sleep}<><(:); \rm -f "${outFile}"; return 1; }; };
    elif ! { ${noVerifyFlag} || [[ "${nnSum}" == '0' ]] || ! ${legacyFlag}; }; then
        nnSumF="$("${nnSum%%\:*}" <(printf '%b' "${outF}"))"; nnSumF="${nnSumF%% *}"; grep -qF "${nnSum#*\:}" <<<"${nnSumF}" || { printf '\n\nWARNING FOR EXTRACTED LOADABLE:\n"%s"\n\nCHECKSUM DOES NOT MATCH EXPECTED VALUE!!!\nDO NOT CONTINUE UNLESS THIS WAS EXPECTED!!!\n\nEXPECTED: %s\nGOT: %s\n\nTHIS CODE WILL NOW REMOVE THE EXTRACTED .SO FILE AND ABORT\nTO FORCE KEEPING THE [POTENTIALLY CORRUPT] .SO FILE, RE-RUN THIS CODE WITH THE "--force" FLAG'  "${outFile:-\(STDOUT\)}" "${nnSum}" "${nnSumF}" >&2; ( read -r -u ${fd_sleep} -t 2 ) {fd_sleep}<><(:); \rm -f "${outFile}"; return 1; };
    fi

    } {fd1}>&1

    { (( ${#FUNCNAME[@]} > 1 )) && [[ "${FUNCNAME[1]}" == '_forkrun_bootstrap_setup' ]]; } || shopt ${extglobState} extglob
}

    local tmp_so dir rf bootstrap_flag need_memfd_create_flag need_memfd_b64_flag need_b64_flag have_memfd_loadables_flag force_flag fast_flag
    local -a candidates

    need_memfd_create_flag=false
    need_memfd_b64_flag=false
    need_b64_flag=false
    have_memfd_loadables_flag=false
    force_flag=false
    fast_flag=false
    bootstrap_flag=false

    # check for -f|--force as input arg
    while true; do
        case "$1" in
            --fast)      fast_flag=true;  shift 1  ;;
            -f|--force)  force_flag=true; shift 1  ;;
            *)           break                     ;;
        esac
    done

    [[ $FORKRUN_MEMFD_LOADABLES ]] && (( FORKRUN_MEMFD_LOADABLES > 2 )) && [[ -f /proc/${BASHPID}/fd/${FORKRUN_MEMFD_LOADABLES} ]] && have_memfd_loadables_flag=true

    # fast "is everything already set up" check for runtime checks
    ${fast_flag} && {
        enable ring_list || {
            ${have_memfd_loadables_flag} && enable -f /proc/${BASHPID}/fd/${FORKRUN_MEMFD_LOADABLES} ring_list
        }
        if ring_list 'ring_funcs' 2>/dev/null && (( ${#ring_funcs[@]} > 0 )); then
            for rf in "${ring_funcs[@]}"; do
                enable "$rf" 2>/dev/null || {
                    fast_flag=false
                    break
                }
            done
        else
            fast_flag=false
        fi
    }
    ${fast_flag} && return 0

    # check for existing b64 array
    (( ${#b64[@]} > 0 )) || need_b64_flag=true

    # check for existing memfd holding b64
    { [[ $FORKRUN_MEMFD_LOADABLES_BASE64 ]] && (( FORKRUN_MEMFD_LOADABLES_BASE64 > 2 )) && [[ -f "/proc/${BASHPID}/fd/${FORKRUN_MEMFD_LOADABLES_BASE64}" ]]; } || need_memfd_b64_flag=true

    # if we dont have the b64 array and there isnt already a memfd holding it (to recover it from) abort
    ${need_b64_flag} && ${need_memfd_b64_flag} && {
        printf '\n\nERROR: There is no b64 array variable to generate the .so from and no memfd to recover the b64 array from. ABORTING!\nNOTE: to re-load the b64 array and setup the loadables again, run  ". %s" again.\n\n' "${BASH_SOURCE[0]}" >&2
        return 1
    }

    # check for the memfd_create loadable
    enable | sed -zE 's/\n/ /g' | grep -qE '(ring_((memfd_create)|(seal)|(list)) .*){3}' || need_memfd_create_flag=true

    # set ARCH. W-REL5-A7: propagate the failure. An unsupported
    # arch used to print INVALID ARCH and then fall through into
    # b64 lookups with ARCH unset, producing a cascade of bad array
    # subscript errors plus a meaningless temp-dir error. Now the
    # arch message is the only output.
    _forkrun_get_arch "$1" || return 1

    # if we need the b64 get it from the memfd
    ${need_b64_flag} && {
        . "/proc/${BASHPID}/fd/${FORKRUN_MEMFD_LOADABLES_BASE64}"
        (( ${#b64[@]} == 0 )) && {
            printf '\n\nERROR: ring_memfd_create is not loaded and there is no b64 array variable to generate the .so from. ABORTING!\nNOTE: to re-load the b64 array and setup the loadables again, run ". %s" again.\n\n' "${BASH_SOURCE[0]}" >&2
            return 1
        }
        need_b64_flag=false
    }

    # if ring_memfd_create isnt loaded then bootstrap it by briefly creating the .so in in a tmpfile and loading it
    ${need_memfd_create_flag} && {
        bootstrap_flag=true

        # Define candidates in order of preference
        candidates=(
            "${FORKRUN_TMPDIR:-}"        # user override via env var
            "${XDG_RUNTIME_DIR:-}"       # Best: Standard, private tmpfs
            "/run/user/${EUID}"          # Fallback XDG
            "/dev/shm"                   # Standard shared memory
            "/run/shm"                   # Legacy shared memory
            "${TMPDIR:-}"                # Standard env var
            "/tmp"                       # Universal fallback
            "${HOME}/.cache"             # User disk fallback
            "python"                     # Fileless fallback via python
            "perl"                       # Fileless fallback via perl
        )

        local py_script='import os,sys,time; fd=-1
try: fd=os.memfd_create("b",0)
except:
 try: import ctypes; fd=ctypes.CDLL(None).memfd_create(b"b",0)
 except: sys.exit(1)
sys.stdout.write(str(os.getpid())+" "+str(fd)+"\n"); sys.stdout.flush()
while True: time.sleep(60)'

        local pl_script='my $a=$ARGV[0]; my $s=($a=~/^x86_64/)?319:($a eq "aarch64"||$a eq "riscv64")?279:($a=~/^ppc64/)?360:($a eq "s390x")?356:0; exit 1 unless $s; my $fd=syscall($s,"b",0); exit 1 if $fd<0; print "$$ $fd\n"; $|=1; while(1){sleep 60;}'

        # try various places to make the tmp .so file to bootstrap
        for dir in "${candidates[@]}"; do
            local helper_fd="" helper_pid="" helper_out_fd=""

            if [[ "$dir" == "python" ]]; then
                if type -P python3 >/dev/null 2>&1; then
                    exec {helper_fd}< <(python3 -c "$py_script" 2>/dev/null)
                elif type -P python >/dev/null 2>&1; then
                    exec {helper_fd}< <(python -c "$py_script" 2>/dev/null)
                else
                    continue
                fi
                read helper_pid helper_out_fd <&$helper_fd
                if [[ -n "$helper_pid" && -n "$helper_out_fd" ]]; then
                    tmp_so="/proc/$helper_pid/fd/$helper_out_fd"
                else
                    [[ -n "$helper_fd" ]] && exec {helper_fd}<&-
                    continue
                fi
            elif [[ "$dir" == "perl" ]]; then
                if type -P perl >/dev/null 2>&1; then
                    exec {helper_fd}< <(perl -e "$pl_script" "$ARCH" 2>/dev/null)
                    read helper_pid helper_out_fd <&$helper_fd
                    if [[ -n "$helper_pid" && -n "$helper_out_fd" ]]; then
                        tmp_so="/proc/$helper_pid/fd/$helper_out_fd"
                    else
                        [[ -n "$helper_fd" ]] && exec {helper_fd}<&-
                        continue
                    fi
                else
                    continue
                fi
            else
                # Skip empty, non-existent, or non-writable directories
                { [[ $dir ]] && [[ -d "$dir" ]] && [[ -w "$dir" ]]; } || continue

                # W-REL5-A4: mktemp O_EXCL in the candidate dir. The old
                # predictable forkrun_boot_PID_RANDOM name let a
                # pre-planted symlink redirect the truncate below into
                # an arbitrary file. mktemp owns the file, so no plant
                # can be followed; failure moves to the next candidate.
                tmp_so="$(mktemp "${dir}/forkrun_boot.XXXXXX" 2>/dev/null)" || continue
            fi

            # Try to extract loadable
            if truncate -s "${b64[$ARCH]%% *}" "${tmp_so}" 2>/dev/null && _forkrun_base64_to_file <<<"${b64[$ARCH]}" "$tmp_so" 2>/dev/null; then
                chmod +x "$tmp_so" 2>/dev/null

                # CRITICAL TEST: Try to Enable loadable
                # This verifies the filesystem allows execution (noexec check)
                if enable -f "$tmp_so" ring_memfd_create ring_seal ring_list ring_pipe 2>/dev/null; then
                    # SUCCESS! The builtin is loaded.
                    need_memfd_create_flag=false
                fi
            fi

            # Clean up
            if [[ -n "$helper_pid" ]]; then
                kill "$helper_pid" 2>/dev/null
                [[ -n "$helper_fd" ]] && exec {helper_fd}<&-
            else
                \rm -f "$tmp_so" 2>/dev/null
            fi

            # break out of loop if we found someplace that works
            ${need_memfd_create_flag} || break
        done

        # If we get here and stil dont have memfd_create we failed --> couldnt find a writable location
        ${need_memfd_create_flag} && {
            printf '\nERROR: could not write and load bootloader for loadable in any temp directory. ABORTING!\n directories checked: %s\nPlease specify a writable directory by calling "FORKRUN_TMPDIR=/path/to/writable/dir _forkrun_bootstrap_setup"\n\n' "${candidates[*]}" >&2
            return 1
        }
    }

    # if we bootstrapped or if force_flag is set, forcible re-create + seal the base64 memfd backup. if force_flag is set close the previous one
    if { ${bootstrap_flag} || ${force_flag}; } && (( ${#b64[@]} > 0 )); then

        # if force_flag is set then close the old base64 memfd
        ${force_flag} && ! ${need_memfd_b64_flag} && exec {FORKRUN_MEMFD_LOADABLES_BASE64}>&-

        # open a memfd, write b64 to it, and seal it
        ring_memfd_create 'FORKRUN_MEMFD_LOADABLES_BASE64' 0
        # W-REL5-A2: shell-local only, never exported. Child processes
        # must not inherit a stale fd number via the environment.
        FORKRUN_MEMFD_LOADABLES_BASE64="${FORKRUN_MEMFD_LOADABLES_BASE64}"
        # W-BASHCOMPAT-BC1: backup the payload for later recovery
        # sourcing. Region copy (~5ms); helper fallback covers
        # curl-idiom sources and marker-less (pre-BC) files.
        _forkrun_b64_backup_to_fd "${BASH_SOURCE[0]}" "${FORKRUN_MEMFD_LOADABLES_BASE64}" \
            || _forkrun_b64_emit_chunked >&${FORKRUN_MEMFD_LOADABLES_BASE64}
        ring_seal "${FORKRUN_MEMFD_LOADABLES_BASE64}"
        need_memfd_b64_flag=false
    fi

    # open a memfd, extract loadable .so to it, and seal it
    ${force_flag} && ${have_memfd_loadables_flag} && exec {FORKRUN_MEMFD_LOADABLES}>&-
    unset "FORKRUN_MEMFD_LOADABLES"
    ring_memfd_create 'FORKRUN_MEMFD_LOADABLES' 0
    # W-REL5-A2: shell-local only, never exported. The staleness
    # re-guard below reads the shell variable in the parent only.
    FORKRUN_MEMFD_LOADABLES="${FORKRUN_MEMFD_LOADABLES}"
    truncate -s "${b64[$ARCH]%% *}" "/proc/self/fd/${FORKRUN_MEMFD_LOADABLES}"
    _forkrun_base64_to_file <<<"${b64[$ARCH]}" "/proc/self/fd/${FORKRUN_MEMFD_LOADABLES}"
    ring_seal "${FORKRUN_MEMFD_LOADABLES}"

    # get list of loadables
    ring_list 'ring_funcs'

    # unload existing ring loadables
    if ${bootstrap_flag}; then
        enable -d ring_memfd_create ring_seal ring_list
    else
        enable -d "${ring_funcs[@]}" ring_list 2>/dev/null || true
    fi

    # load ring loadables exclusively from memfd
    enable -f "/proc/self/fd/${FORKRUN_MEMFD_LOADABLES}" "${ring_funcs[@]}" ring_list

    # clear massive b64 array
    unset "b64"
    # W-REL5-A2: shell-local readiness flag, never exported. The
    # wrapper re-guard reads it in this shell only; exported copies
    # would hand children a stale claim about fds they do not own.
    FORKRUN_RING_ENABLED=true

    return 0
}



_forkrun_b64_emit_chunked() {
    # Emit b64[] as line-bounded chunked appends (W-BASHCOMPAT-BC1).
    # A single 0.9MB `declare` dies on older bash before enable -f
    # ever runs; no line here approaches that size (32KiB pieces).
    # Keys sorted for byte-stable output. MUST stay in sync with the inline copies in
    # ring_loadables/update_frun_base64.bash and
    # ring_loadables/local_compile/compile.new.bash (same
    # algorithm). Caller redirects stdout (a file splice or the
    # base64-backup memfd write).
    # Speed: values stream through read -N (C-speed buffered reads;
    # bash substring copies cost ~90ms here; a printf+fold pipeline
    # is lossy — read(1) strips the newline delimiters, so folded
    # output cannot reassemble exactly). Plain base64 runs emit BARE
    # (no quoting work); only chunks with other bytes pay %q
    # (~1ms/32KiB). The case guard is a basic glob (no extglob
    # needed); bare emission is exact for [A-Za-z0-9+/=] (no
    # glob/tilde/history/quote meaning in an assignment RHS).
    # Decoded-byte checksums at bootstrap fail loudly on any
    # quoting bug — never silently.
    local _bck _bcp
    printf 'declare -A b64=()\n'
    while IFS= read -r _bck; do
        [[ -n ${_bck} ]] || continue
        if [[ -z ${b64[${_bck}]} ]]; then
            printf 'b64[%q]+=%q\n' "${_bck}" ""
            continue
        fi
        # NOTE: no herestring (<<< appends \n); printf %s adds nothing.
        while IFS= read -r -N 32768 _bcp || [[ -n ${_bcp} ]]; do
            case ${_bcp} in
                *[!A-Za-z0-9+,/=]*)
                    printf 'b64[%q]+=%q\n' "${_bck}" "${_bcp}" ;;
                *)
                    printf 'b64[%s]+=%s\n' "${_bck}" "${_bcp}" ;;
            esac
        done < <(printf '%s' "${b64[${_bck}]}")
    done < <(printf '%s\n' "${!b64[@]}" | LC_ALL=C sort)
}


_forkrun_b64_backup_to_fd() {
    # Copy the payload region (START..END markers) of a frun.bash
    # file into an open fd (W-BASHCOMPAT-BC1). C-speed (~5ms) where
    # bash-level re-emission costs ~90ms. Returns nonzero (caller
    # falls back to _forkrun_b64_emit_chunked) when the source is
    # unreadable (e.g. source <(curl...) process substitution,
    # already consumed) or predates END markers. Marker lines are
    # comments, so the copy sources exactly like the file region.
    #
    # Marker strings are ASSEMBLED, never literal: line-oriented
    # marker scans (the CI verify awk, twin tooling, sh-format)
    # must match only real marker lines, never this code.
    local _src=$1 _fd=$2 _mk_s _mk_e
    _mk_s='# <@@@@@< _BASE64_'
    _mk_s+='START_ >@@@@@> #'
    _mk_e='# <@@@@@< _BASE64_'
    _mk_e+='END_ >@@@@@> #'
    case ${_src} in
        /dev/fd/*|/proc/self/fd/*) return 1 ;;
    esac
    [[ -r ${_src} ]] || return 1
    grep -q "${_mk_e}" "${_src}" || return 1
    sed -n "/${_mk_s}/,/${_mk_e}/p" "${_src}" >&${_fd} || return 1
    return 0
}


_forkrun_file_to_base64() {

   # local nn kk kk0 k1 k2 out out0 outF outN v1 v2 nnSum hexProg quoteFlag noCompressFlag IFS IFS0
    local extglobState

 #   local -a charmap compressI compressV outA nnSumA
    local LC_ALL=C

    [[ "${extglobState}" == '-'[su] ]] || {
        if shopt extglob &>/dev/null; then
            extglobState='-s'
        else
            extglobState='-u'
        fi
    }
    shopt -s extglob
    # parse inputs

    local quoteFlag=false
    local noCompressFlag=false
    local legacyFlag=false

    while true; do
        case "${1}" in
            -q|--quote)
                quoteFlag=true
                shift 1
            ;;
            -n|-nc|--no-compress|--no-compression)
                noCompressFlag=true
                shift 1
            ;;
            -l|--legacy)
                legacyFlag=true
            ;;
            *) break ;;
        esac
    done

    [[ -f "${1}" ]] || {

        printf '\nERROR: "%s" not found. ABORTING.\n' "${1}" >&2
        return 1
    }

    ${legacyFlag} && {

    # define char mapping array that convero 0-63 --> [0-9][a-z][A-Z]@_ (bash 64# chars)
    charmap=($(printf '%s ' {0..9} {a..z} {A..Z} '@' '_'))
    outN=0
    outA=()

    # to dump the binary as ascii hexidecimals , we need od or hexdump
    if type -p od &>/dev/null; then
        hexProg='od -x'

    elif type -p hexdump &>/dev/null; then
        hexProg='hexdump'
    else
        return 1
    fi

    # map each 12-bit segment (3x ascii hex chars, each representing 4 bits of data) into 2 base64 ascii chars (each representing 6 bits of data)
    while read -r -N 3 nn; do
        nn="${nn%$'\n'}"
        (( outN = outN + ${#nn} ))
        until (( ${#nn} == 3 )); do
            nn="${nn}"'0'
        done
        (( k1 = ( 16#${nn} >> 6 ) ));
        (( k2 = ( 16#${nn} % 64 ) ));
        outA+=("${charmap[$k1]}" "${charmap[$k2]}")
    done < <(${hexProg} -v <"${1}" | head -n -1 | sed -E 's/^[0-9a-f]+[[:space:]]+//; s/([0-9a-f]{2})([0-9a-f]{2})/\2\1/g; s/[[:space:]]//g' | sed -zE 's/\n//g');

    IFS=
    out="${outA[*]}"
    unset IFS

    }

    (( outN = ( outN >> 1 ) << 1 ))

    # get orig file size
    if type -p stat &>/dev/null; then
        outB="$(stat -c %s "$1")"
    elif type -p wc &>/dev/null; then
        outB="$(wc -c <"$1")"
    else
        outB=0
    fi

    # embed checksums
    if type -p md5sum &>/dev/null; then
        nnSum="$(md5sum "$1")"
        nnSumA[0]="${nnSum%%[ \t]*}"
        nnSumA[0]='md5sum:'"${nnSumA[0]}"
    else
        nnSumA[0]=0
    fi
    if type -p sha256sum &>/dev/null; then
        nnSum="$(sha256sum "$1")"
        nnSumA[1]="${nnSum%%[ \t]*}"
        nnSumA[1]='sha256sum:'"${nnSumA[1]}"
    else
        nnSumA[1]=0
    fi

    # compress base64 and assemble the header
    if ${noCompressFlag} || ! ${legacyFlag}; then
        printf -v out0 '%s\n' "${outN} ${outB}" "${nnSumA[@]}"
    else
        # initial compression run
        : "${testFlag:=true}"
        compressI=('~' '`' '!' '#' '$' '%' '^' '&' '*' '(' ')' '-' '+' '=' '{' '[' '}' ']' ':' ';' '<' ',' '>' '.' '?' '/' '|')
        compressV=()
        kk=0
        for kk0 in 7 6 5 4 3; do
        mapfile -t compressV0 < <({ sed -E 's/(00+)(([^0]+0?[^0]+)*)/\1\n\2/g; s/([^0]+)/\1\n/g' <<<"${out}"; sed -E 's/^((....)*).*$/\1/; s/^(.)(.)(.)(.*)$/\1\2\3\4 \2\3\4  \3\4   \4   /; s/(....)/\1\n/g' <<<"${out}" | sed -zE 's/^(....)\n/\1\n\1\n/; s/\n(....)\n(....)\n(....)/\1\n\1\n\1\2\n\2\n\2\3\n\3\n\3/g'; X="${out:0:1}"; while read -r -N 1 x; do if [[ "$x" == "${X: -1}" ]] && (( ${#X} < 32 )); then X+="$x"; else (( ${#X} > 1 )) && echo "$X"; X="$x"; fi; done <<<"$out"; } | grep -E '..' | sort | uniq -c | sed -E 's/^[ \t]+//' | grep -vE '^1 ' | sort -nr -k1,1 | while read -r v1 v2; do (( v0 = v1 * ${#v2} - v1 - ${#v2} )); printf '%s %s %s %s\n' "$v0" "${#v2}" "$v1" "$v2"; done | grep -vE '^-' | sort -nr -k 1,1 | head -n $kk0 | sort -nr -k2,2 | sed -E 's/^([0-9]+ ){3}//')
        compressV+=("${compressV0[@]}")
        for (( ; kk<${#compressV[@]}; kk++)); do
            out="${out//"${compressV[$kk]}"/"${compressI[$kk]}"}"
        done
        done

        # 2 final compression runs where we re-generate the list of possible replacements and expand it to also look for simple repeated chars (with a limit of a maximum of 32 chars)
        for kk0 in 1 2; do
            compressV[$kk]="$({ { sed -E 's/(00+)(([^0]+0?[^0]+)*)/\1\n\2/g; s/([^0]+)/\1\n/g' <<<"${out}"; sed -E 's/^((....)*).*$/\1/; s/^(.)(.)(.)(.*)$/\1\2\3\4 \2\3\4  \3\4   \4   /; s/(....)/\1\n/g' <<<"${out}" | sed -zE 's/^(....)\n/\1\n\1\n/; s/\n(....)\n(....)\n(....)/\1\n\1\n\1\2\n\2\n\2\3\n\3\n\3/g'; X="${out:0:1}"; while read -r -N 1 x; do if [[ "$x" == "${X: -1}" ]] && (( ${#X} < 32 )); then X+="$x"; else (( ${#X} > 1 )) && echo "$X"; X="$x"; fi; done <<<"$out"; } | grep -E '..' | sort | uniq -c | sed -E 's/^[ \t]+//'; { read -r -N 1 y; while read -r -N 1 x; do if [[ "$x" == "${y: -1}" ]]; then y+="$x"; else echo "$y"; read -r -N 1 y; fi; done; } <<<"${out}" | grep -E '..' | sort | uniq -c| sed -E 's/^[ \t]+//' | while read -r v1 v2; do if ((${#v2} > 32 )); then (( v1 = v1 * ( ${#v2} / 32 ) )); v2="${v2:0:32}"; fi; printf '%s %s\n' "$v1" "$v2"; done } | grep -vE '^1 '   | sort -nr -k1,1 | while read -r v1 v2; do (( v0 = v1 * ${#v2} - v1 - ${#v2} )); printf '%s %s %s %s\n' "$v0" "${#v2}" "$v1" "$v2"; done | grep -vE '^-' | sort -nr -k 1,1 | head -n 1 | sed -E 's/^([0-9]+ ){3}//')"
            out="${out//"${compressV[$kk]}"/"${compressI[$kk]}"}"
            ((kk++))
        done

        printf -v out0 '%s\n' "${outN} ${outB}" "${nnSumA[@]}" "${compressV[@]}"
    fi

    ${legacyFlag} || {
        # new method using standard base64 and gzip
        if ${noCompressFlag}; then
            out=$'\035'"$(base64 -w 0 <"${1}")"
        else
            out=$'\035'$'\036'"$(gzip -9 -c <"${1}" | base64 -w 0)"
        fi
    }

    # combine header and base64
    printf -v outF '%s'$'\034''%s' "${out0%$'\n'}" "${out}"

    # print output, optionally quoted
    if ${quoteFlag}; then
        printf '%q' "${outF}"
    else
        printf '%s' "${outF}"
    fi


    # W-REL5-E7: unconditional extglob restore (the old self-guard
    # skipped the restore when the caller matched *'frun'* — but both
    # repo callers run in $() subshells whose shopt state is discarded
    # on exit anyway, so the guard was inert there and only leaked
    # extglob into direct interactive callers with frun-named
    # functions. Restore unconditionally: leave no trace.
    shopt ${extglobState} extglob
}

unset "b64"

# <@@@@@< _BASE64_START_ >@@@@@> #

# W-BASHCOMPAT-BC1: chunked b64 payload, 32KiB %q appends (see _forkrun_b64_emit_chunked; regenerated region, do not hand-edit).
declare -A b64=()
b64[x86_64_v2]+=$'0 249480\nmd5sum:edf29c00ea3125baa454d7d6e6a494a7\nsha256sum:5978a7494a6e8c04d5264453a1b44be88a061f2b2f9848f51a8bb0cead29ea0d\034\035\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'
b64[x86_64_v2]+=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
b64[x86_64_v2]+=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
b64[x86_64_v2]+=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
b64[x86_64_v2]+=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
b64[x86_64_v3]+=$'0 257672\nmd5sum:1c4998acf84252122aa2125e5d4bccb3\nsha256sum:b95e2bc517696c5533dbdfa99c453d5c66a53cbd3c45e95655add894de7f3dbe\034\035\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'
b64[x86_64_v3]+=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
b64[x86_64_v3]+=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
b64[x86_64_v3]+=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
b64[x86_64_v3]+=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
b64[x86_64_v4]+=$'0 257672\nmd5sum:a498cdf27d52ec4756e2d04776ae7d69\nsha256sum:ebf2c8b3cd4e31db802e3b00c4daa0cb582f0d8407c75dbe190d81d059e6e938\034\035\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'
b64[x86_64_v4]+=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
b64[x86_64_v4]+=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
b64[x86_64_v4]+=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
b64[x86_64_v4]+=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
# <@@@@@< _BASE64_END_ >@@@@@> #

# W-REL5-A5: source-time nounset guard. Sourcing inherits the caller
# positional list and _forkrun_bootstrap_setup reads $1, so sourcing
# under set -u aborted the sourcing shell before any frun call ran.
_frun_saved_u_at_source=$-
set +u
_forkrun_bootstrap_setup --force
if [[ "${_frun_saved_u_at_source}" == *u* ]]; then set -u; else set +u; fi
unset _frun_saved_u_at_source
