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
        FORKRUN_EXTRA_VARS+=" FORKRUN_EXTRA_VARS ${FORKRUN_EXTRA_FUNCS:+FORKRUN_EXTRA_FUNCS} ${FORKRUN_EXTRA_SETUP:+FORKRUN_EXTRA_SETUP} ${FORKRUN_RETRY_LIMIT:+FORKRUN_RETRY_LIMIT} ${FORKRUN_PREEMPT_MODE:+FORKRUN_PREEMPT_MODE} ${FORKRUN_SWEEP_ARGS:+FORKRUN_SWEEP_ARGS} ${FORKRUN_TRUST_RESUME:+FORKRUN_TRUST_RESUME} ${FORKRUN_DEBUG:+FORKRUN_DEBUG} ${FORKRUN_TEST_FALLOW_PIDFILE:+FORKRUN_TEST_FALLOW_PIDFILE} ${FORKRUN_TEST_INDEXER_PIDFILE:+FORKRUN_TEST_INDEXER_PIDFILE} ${FORKRUN_TEST_INGEST_PIDFILE:+FORKRUN_TEST_INGEST_PIDFILE} ${FORKRUN_TEST_DPL_FRONTIER_OUTFILE:+FORKRUN_TEST_DPL_FRONTIER_OUTFILE} ${FORKRUN_TEST_DPL_CLASSIFY_TRACE:+FORKRUN_TEST_DPL_CLASSIFY_TRACE} ${FORKRUN_TEST_CLEANROOM_PIDFILE:+FORKRUN_TEST_CLEANROOM_PIDFILE} ${FORKRUN_C_STDIN:+FORKRUN_C_STDIN} ${FORKRUN_NUMA_INGEST:+FORKRUN_NUMA_INGEST} ${FORKRUN_NUMA_INGEST_NODES:+FORKRUN_NUMA_INGEST_NODES} ${FORKRUN_NUMA_INGEST_CLAIM:+FORKRUN_NUMA_INGEST_CLAIM} ${FORKRUN_NUMA_INGEST_REPORT:+FORKRUN_NUMA_INGEST_REPORT} ${FORKRUN_NUMA_BLIND:+FORKRUN_NUMA_BLIND} ${FORKRUN_NUMA_INGEST_ZC:+FORKRUN_NUMA_INGEST_ZC} ${FORKRUN_FALLOW_QUANTUM:+FORKRUN_FALLOW_QUANTUM} ${FORKRUN_FALLOW_TELEMETRY:+FORKRUN_FALLOW_TELEMETRY} "


        # Preserve the caller's ORIGINAL soft/hard NOFILE limits for the
        # G8 resource preflight guard inside the clean shell; the
        # cleanroom raises soft to hard for engine operation, which
        # would otherwise hide an insufficient caller soft limit.
        local _fr_orig_fd_soft="$(ulimit -Sn 2>/dev/null || echo unknown)"
        local _fr_orig_fd_hard="$(ulimit -Hn 2>/dev/null || echo unknown)"
        local FORKRUN_FRUN_SRC="ulimit -n $(ulimit -Hn)"$'\n'
        FORKRUN_FRUN_SRC+="FORKRUN_ORIG_FD_SOFT='${_fr_orig_fd_soft}'"$'\n'
        FORKRUN_FRUN_SRC+="FORKRUN_ORIG_FD_HARD='${_fr_orig_fd_hard}'"$'\n'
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

    # --- G8 RESOURCE PREFLIGHT: RLIMIT_NOFILE (fail before ring_init/forks) ---
    # Mirrors python/forkrun/_fdguard.py (per-worker 6, per-node 8, +64
    # safety over current open descriptors). Never raises limits; reports
    # soft vs hard insufficiency explicitly so partial worker creation /
    # mysterious EMFILE deaths cannot happen.
    if (( nWorkersMax > 0 )); then
        local -a _fr_fd_entries=(/proc/self/fd/*)
        local _fr_base_fds=${#_fr_fd_entries[@]}
        local _fr_req_fds=$(( _fr_base_fds + 6 * nWorkersMax + 8 * FORKRUN_NUM_NODES + 64 ))
        local _fr_soft_fds _fr_hard_fds
        _fr_soft_fds="${FORKRUN_ORIG_FD_SOFT:-$(ulimit -Sn 2>/dev/null)}"
        _fr_hard_fds="${FORKRUN_ORIG_FD_HARD:-$(ulimit -Hn 2>/dev/null)}"
        [[ "$_fr_soft_fds" == "unlimited" ]] && _fr_soft_fds=999999999
        [[ "$_fr_hard_fds" == "unlimited" ]] && _fr_hard_fds=999999999
        if [[ "$_fr_soft_fds" =~ ^[0-9]+$ ]] && (( _fr_soft_fds < _fr_req_fds )); then
            if [[ "$_fr_hard_fds" =~ ^[0-9]+$ ]] && (( _fr_hard_fds < _fr_req_fds )); then
                echo "forkrun [FATAL]: RLIMIT_NOFILE hard limit ${_fr_hard_fds} is below the required ${_fr_req_fds} descriptors for workers=${nWorkersMax} nodes=${FORKRUN_NUM_NODES} (soft=${_fr_soft_fds}); this limit cannot be raised by the process — lower workers/nodes or raise the hard limit externally before running." >&2
            else
                echo "forkrun [FATAL]: RLIMIT_NOFILE soft limit ${_fr_soft_fds} is below the required ${_fr_req_fds} descriptors for workers=${nWorkersMax} nodes=${FORKRUN_NUM_NODES} (hard limit ${_fr_hard_fds}); raise the soft limit in this shell (e.g. 'ulimit -n ${_fr_req_fds}' or higher); refusing to start workers." >&2
            fi
            NORMAL_EXIT_FLAG=true
            return 1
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

declare -A b64=()   # removed base64
# <@@@@@< _BASE64_END_ >@@@@@> #

# W-REL5-A5: source-time nounset guard. Sourcing inherits the caller
# positional list and _forkrun_bootstrap_setup reads $1, so sourcing
# under set -u aborted the sourcing shell before any frun call ran.
_frun_saved_u_at_source=$-
set +u
_forkrun_bootstrap_setup --force
if [[ "${_frun_saved_u_at_source}" == *u* ]]; then set -u; else set +u; fi
unset _frun_saved_u_at_source
