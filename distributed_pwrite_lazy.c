/* distributed_pwrite_lazy.c — WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1
 *
 * OPT-IN distributed NUMA ingest mode. Included INTO forkrun_ring.c so it can
 * reuse production's single shared memfd `outfd`, `state`, `g_state->meta_ring`,
 * `chunk_queue`, `ingest_publish_idx`, `evfd_indexer_arr`, `evfd_chunk_done`,
 * `pull_fire_alarm_reason`, `emergency_abort`, `g_logical_to_phys_map`,
 * `META_RING_*`, `FR_MINOR_MASK`, `EXECUTION_*`, `sys_*`, `pin_to_numa_node`.
 *
 * NOT a separate ring, NOT a second consumer, NOT a per-node memfd, NOT an
 * intermediate destination, NOT post-ingest assembly. Production ring + fallow
 * + consumer unchanged. Default mode unaffected. No `mbind`. No
 * `MADV_POPULATE_WRITE`. No prefault. No mmap dest. No memcpy dest. `pwrite`.
 */
#include <pthread.h>
#include <errno.h>
#include <ctype.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define FR_DIST_MODE_NAME "distributed-pwrite-lazy"
#define FR_DIST_DEFAULT_Q (2u * 1024u * 1024u) /* provisional; production 2MiB base; NOT 256KiB */
#define FR_DIST_MAX_NODES FR_MAX_LOGICAL_NODES

#ifndef __NR_set_mempolicy
#define __NR_set_mempolicy 238
#endif
#ifndef MPOL_BIND
/* MPOL_BIND is 2 (1 is MPOL_PREFERRED). This fallback was 1 --
 * masked in practice because forkrun_ring.c defines MPOL_BIND=2
 * before including this file -- but a wrong fallback is a latent
 * trap; corrected per external review R2. */
#define MPOL_BIND 2
#endif
#ifndef MPOL_DEFAULT
#define MPOL_DEFAULT 0
#endif
/* get_mempolicy readback (best-effort; absence => fail-closed in strict mode) */
#if defined(__x86_64__) && !defined(__NR_get_mempolicy)
#define __NR_get_mempolicy 239
#endif

/* per-executor instrumentation */
struct fr_dist_node_stat {
    unsigned long claims_acquired;
    unsigned long bytes_acquired;
    unsigned long bytes_materialized;
    unsigned long write_failures;
    unsigned long input_ns;
    unsigned long materialize_ns;
    int affinity_ok;
    int mempolicy_ok;
    int set_mempolicy_calls;
    int node;
    int started;
    /* Phase A admission-window diagnostics (FORKRUN_DPL_ADMISSION_STATS).
       Written only by the owning executor thread; aggregated after join in
       fr_dist_report. Zero when the switch is off. This attributes ONLY
       fr_dist_wait_window's admission-mutex lock usage, never the later
       descriptor-commit/publication c->mu critical sections. */
    unsigned long adm_attempts;
    unsigned long adm_immediate_proceed;
    unsigned long adm_proceed_after_wait;
    unsigned long adm_terminal_stop;
    unsigned long adm_window_full_attempts;
    unsigned long adm_window_full_observations;
    unsigned long adm_cv_waits;
    unsigned long adm_cv_timeouts;
    unsigned long adm_cv_wakeups;
    unsigned long adm_cv_errors;
    unsigned long adm_mutex_wait_ns;
    unsigned long adm_mutex_hold_ns;
    unsigned long adm_cv_wait_ns;
    unsigned long adm_wake_to_admit_count;
    unsigned long adm_wake_to_admit_ns;
    unsigned long adm_window_min;
    unsigned long adm_window_max;
};

struct fr_dist_adm_totals {
    unsigned long attempts;
    unsigned long immediate_proceed;
    unsigned long proceed_after_wait;
    unsigned long terminal_stop;
    unsigned long window_full_attempts;
    unsigned long window_full_observations;
    unsigned long cv_waits;
    unsigned long cv_timeouts;
    unsigned long cv_wakeups;
    unsigned long cv_errors;
    unsigned long mutex_wait_ns;
    unsigned long mutex_hold_ns;
    unsigned long cv_wait_ns;
    unsigned long wake_to_admit_count;
    unsigned long wake_to_admit_ns;
    unsigned long window_min;
    unsigned long window_max;
};

struct fr_dist_ctx {
    int infd;
    int outfd;
    int num_nodes;              /* number of selected executors */
    int global_num_nodes;       /* global logical-node index space; separate from num_nodes */
    int *nodes;                 /* selected eligible logical nodes */
    int wake_r;                 /* per-run private cancellation wake pipe read end */
    int wake_w;                 /* per-run private cancellation wake pipe write end */
    unsigned long Q;
    /* shared ordered input acquisition + claim */
    unsigned long next_claim;   /* atomic FAA */
    unsigned long input_turn;   /* ordered input acquisition ticket */
    unsigned long eof_claim;    /* first claim at/after EOF; ~0 if none */
    int eof_seen;
    int cancelled;
    int failed;
    int limit_reached;            /* -n cutoff: scanners done, stop admitting (R5-02) */
    int direct_refused;           /* direct pipe splice refused; use backup rung only */
    /* ordered publication reorder buffer */
    unsigned long next_publish; /* claim order */
    int last_target;            /* ordinary producer last_target; EOF target=last_target+1; -1 if none */
    int *claim_done;            /* size = capacity */
    unsigned long *claim_off;   /* global raw_offset per claim */
    unsigned long *claim_len;
    int *claim_node;            /* assigned target_node per claim */
    unsigned long published_count;
    int publisher_active;         /* under mu: single-flight publish walk */
    unsigned long capacity;
    /* Windowed claim indexing (unknown-size sources only): arrays are
     * sized claim_window and indexed i % claim_window; slot reuse is
     * gated by next_publish_mirror (atomic mirror of next_publish):
     * claim i+W allocates only after claim i is published, and a
     * published claim's array slot is never read again. 0 = absolute
     * indexing (sized regular files, exact capacity, attach path). */
    unsigned long claim_window;
    unsigned long next_publish_mirror;   /* atomic; publisher stores */
    /* known total for regular file */
    unsigned long total_known;  /* ~0 if unknown */
    /* global ordered output offset base (production global raw_offset space) */
    pthread_mutex_t mu;
    pthread_cond_t cv_input;
    pthread_cond_t cv_publish;
    pthread_cond_t cv_done;
    /* stats */
    struct fr_dist_node_stat *stats;
    unsigned long total_claims;
    unsigned long total_acquired;
    unsigned long total_materialized;
    unsigned long total_write_failures;
    /* G2 restart-attach: absolute origin of this generation's claim 0 in the
       source (0 fresh; byte frontier B on attach). Claim i's raw offset is
       claim_origin + (i - claim_base) * Q; fresh runs keep origin==base==0
       so the formula reduces to the original i*Q. */
    unsigned long claim_base;
    unsigned long claim_origin;
    int attach_mode;              /* R5-17.7: 1 iff this generation attached
                                   * to a predecessor frontier (G2 restart);
                                   * reported so analysis never confuses a
                                   * generation-local report with a fresh run. */
    unsigned long published_bytes;
    /* Track 3 NUMA-blind: executors impose NO node affinity and NO
       memory policy (ordinary OS placement).  Shard ownership and
       publication are identical; only fr_dist_setup_node's placement
       syscalls are skipped.  Attestation mode_code is 2 (vs 1 aware).
       Set from the "numa-blind-v1" argv token (shim/Bash transport);
       never from ambient env here -- the caller owns the contract. */
    int numa_blind;
    /* Inherited source offset (F-PY-UMA1 / INVARIANTS §16, §20):
     * the coordinate base is byte 0, ALWAYS. DPL entry resets a
     * regular-file fd to 0 (SEEK_SET) instead of querying SEEK_CUR
     * -- query-then-trust on a fork-shared offset is the exact
     * violation §16 bans (32 stale-head drops in F-PY-UMA1). The
     * field remains as the attested record of the reset base
     * (always 0 today); source offsets are src_base + raw_off so
     * the arithmetic has one shape. */
    unsigned long src_base;
    /* Rental-prep zero-copy variant: regular-file chunks transfer via
       copy_file_range(infd@raw_off -> outfd@raw_off) directly in the
       kernel -- one copy, no staging buffer, and reads parallelize
       across executors (no input_turn serialization).  Pipes and
       unknown-size sources keep the read+pwrite path.  Set from the
       "zero-copy-v1" argv token; orthogonal to placement (blind +
       zero-copy is a valid combination). */
    int zero_copy;
    /* pread-only experiment (single-file review Hunch 1): parallel
     * explicit-offset pread, no CFR/splice rungs. Implemented as
     * zero_copy + pre-latched rungs; counted separately from
     * zc_fallbacks so the experiment is identifiable in reports. */
    int pread_only;
    int src_is_regular;
    int zc_pipe_bytes;              /* F_GETPIPE_SZ after sizing (single-file review Hunch 2) */
    int no_copy_range;              /* latched on first EXDEV/EOPNOTSUPP */
    int no_splice;                  /* latched on first splice refusal */
    unsigned long max_read_ahead;   /* atomic: peak (next_claim-next_publish) */
    /* Phase A admission-window diagnostics switch, resolved once at entry
       from FORKRUN_DPL_ADMISSION_STATS. 0 = disabled (no timing/capture). */
    int adm_stats;
    unsigned long zc_cfr_bytes;     /* atomic: bytes served by CFR rung */
    unsigned long zc_splice_bytes;  /* atomic: bytes served by file double-splice */
    unsigned long zc_pipe_data_bytes; /* atomic: bytes served by pipe rungs */
    unsigned long zc_fallback_bytes;  /* atomic: bytes served by fallback rungs */
    unsigned long zc_fallbacks;     /* atomic: chunks that fell back */
    unsigned long zc_pipe_chunks;   /* atomic: pipe chunks served by splice */
    unsigned long zc_cfr_chunks;    /* atomic: file chunks served by CFR */
    unsigned long zc_splice_chunks; /* atomic: file chunks served by double-splice */
    /* Serializes rung-2 splice() calls against the SHARED source:
       simultaneous splicing from one source by many processes is
       catastrophically slow in the kernel (project history), so
       file-input double-splice is used one call at a time.  The
       pipe-input path needs no mutex -- input_turn already
       serializes it by construction. */
    pthread_mutex_t splice_mu;
};

static inline unsigned long fr_dist_slot(const struct fr_dist_ctx *c, unsigned long i) {
    return c->claim_window ? (i % c->claim_window) : i;
}

#ifdef FR_DIST_TEST_CRASHPOINTS
static int fr_dist_crash_at(int n);
#else
#define fr_dist_crash_at(n) 0
#endif

static unsigned long fr_dist_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)ts.tv_sec * 1000000000ul + (unsigned long)ts.tv_nsec;
}

static void fr_dist_wake_all(struct fr_dist_ctx *c) {
    /* M0B ordered teardown. (1) publish cancellation; (2) signal input-wait cancellation
       BEFORE needing any mutex a blocked reader might need; (3) wake condition waiters;
       (4) executors exit; (5) join; (6) release. No `fr_dist_fail` under c->mu. */
    __atomic_store_n(&c->cancelled, 1, __ATOMIC_SEQ_CST);
    if (c->wake_w >= 0) { unsigned char b = 1; (void)sys_write(c->wake_w, &b, 1); }
    pthread_mutex_lock(&c->mu);
    __atomic_store_n(&c->cancelled, 1, __ATOMIC_SEQ_CST);
    pthread_cond_broadcast(&c->cv_input);
    pthread_cond_broadcast(&c->cv_publish);
    pthread_cond_broadcast(&c->cv_done);
    pthread_mutex_unlock(&c->mu);
}

static void fr_dist_fail(struct fr_dist_ctx *c) {
    __atomic_store_n(&c->failed, 1, __ATOMIC_SEQ_CST);
    pull_fire_alarm_reason(2);
    fr_dist_wake_all(c);
}

/* robust read: partial + EINTR; returns bytes read (0=EOF, -1=error) */
/* M0B interruptible ordered input read. Called WITHOUT holding c->mu (so failure/wakeup can proceed).
   Single serialized reader (input_turn); no concurrent reads of `infd`. Positive short reads accumulate;
   actual `read==0` => EOF; `-1`=>error; `FR_DIST_READ_CANCELLED`=>cancelled/failed/abort. No timeout.
   `poll(infd + private cancellation wake pipe + evfd_ingest_eof, -1)`; reads only when readable;
   `O_NONBLOCK` NOT set (caller's shared open-file description untouched).
   Parity-1 external-abort wake: the private wake pipe is written only by in-process
   `fr_dist_wake_all`; a parent/external `ring_abort` sets shared `emergency_abort` and
   blasts `evfd_ingest_eof` (pull_fire_alarm_reason), so that eventfd is co-polled here.
   On abort we return WITHOUT draining it (scanner semantics preserved; scanners exit via
   the emergency flag). A non-abort token (not expected while executors are active: the
   EOF sentinel is published only after join) is NEVER drained either (R5-13 completion,
   EOF_PROTOCOL Sec.2: write-once terminal broadcast, non-semaphore -- draining would
   consume a sibling waiter's terminal wakeup). Instead this waiter records the
   observation and drops the fd from its own poll set for the rest of the call, so the
   level-readable eventfd cannot busy-spin here; the 50ms slices + loop-top flag
   checks still bound abort observation. */
#define FR_DIST_READ_CANCELLED (-2L)
static long fr_dist_read_claim(struct fr_dist_ctx *c, unsigned char *buf, unsigned long want) {
    unsigned long got = 0;
    int infd = c->infd; int wake_r = c->wake_r;
    int eof_seen = 0;   /* R5-13: evfd_ingest_eof observed here; excluded from
                         * later polls in this call (never drained). */
    while (got < want) {
        if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            atomic_load_relaxed(&state[0].emergency_abort))
            return FR_DIST_READ_CANCELLED;
        /* R5-02: cutoff landed mid-fill: stop consuming at once,
         * whatever is buffered. (Previously gated on got==0, which
         * a live producer never satisfies -- executors looped
         * fill->discard past the cutoff forever on infinite pipes.)
         * Buffered bytes are discarded by the caller's limit gate:
         * they lie beyond the -n window by definition. */
        if (__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED))
            return FR_DIST_READ_CANCELLED;
        struct pollfd pf[3]; int np = 0;
        pf[np].fd = infd; pf[np].events = POLLIN | POLLPRI | POLLHUP | POLLERR; pf[np].revents = 0; np++;
        int i_wake = -1, i_eof = -1;
        if (wake_r >= 0) { i_wake = np; pf[np].fd = wake_r; pf[np].events = POLLIN; pf[np].revents = 0; np++; }
        if (evfd_ingest_eof >= 0 && !eof_seen) { i_eof = np; pf[np].fd = evfd_ingest_eof; pf[np].events = POLLIN; pf[np].revents = 0; np++; }
        /* Bounded slices (R5-02): a live pipe producer keeps this
         * readable forever; without a timeout the cutoff set by
         * scanners mid-fill would never be observed. 50ms matches
         * the cv_input parity slices. */
        int pr = poll(pf, (nfds_t)np, 50);
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        if (i_wake >= 0 && (pf[i_wake].revents & POLLIN)) {
            /* Do NOT drain wake_r (review-4 lost-wakeup race: a peer
             * draining between our cancel-check and poll would strand
             * us in poll(-1) forever). Level-triggered: the byte stays
             * until teardown; loop-top rechecks observe it. */
            if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
                __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
                atomic_load_relaxed(&state[0].emergency_abort))
                return FR_DIST_READ_CANCELLED;
            continue;
        }
        if (i_eof >= 0 && (pf[i_eof].revents & POLLIN)) {
            /* External-abort wake (parity-1). Abort: return WITHOUT draining
               evfd_ingest_eof (see header). Non-abort token: NEVER drain
               (R5-13); record observation, drop fd from this call's poll
               set, recheck authoritative flags at loop top. */
            if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
                __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
                atomic_load_relaxed(&state[0].emergency_abort))
                return FR_DIST_READ_CANCELLED;
            eof_seen = 1;
            continue;
        }
        if (pf[0].revents & POLLNVAL) return -1;
        if (pf[0].revents & (POLLIN | POLLPRI | POLLHUP | POLLERR)) {
            ssize_t n = read(infd, buf + got, (size_t)(want - got));
            if (n == 0) break;                    /* actual EOF */
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return -1;                        /* input error / broken pipe */
            }
            got += (unsigned long)n;              /* short read accumulated; NOT EOF */
            if (__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED))
                return FR_DIST_READ_CANCELLED;
            if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
                __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
                atomic_load_relaxed(&state[0].emergency_abort))
                return FR_DIST_READ_CANCELLED;    /* don't publish consumed bytes after cancellation */
        }
    }
    return (long)got;
}

static int fr_dist_transfer_cancelled(struct fr_dist_ctx *c);

/* robust pwrite: partial writes + EINTR; global offset; no lseek; no writes outside.
 * Cancellable (single-file review): ENOSPC retry and EAGAIN paths
 * check cancellation, else a wedged fallow hangs teardown. c may be
 * NULL only where the caller has already established no-cancel. */
static int fr_dist_pwrite_full_ctx(struct fr_dist_ctx *c, int fd, const unsigned char *buf, unsigned long len,
                               unsigned long off) {
    unsigned long done = 0;
    while (done < len) {
        if (c && fr_dist_transfer_cancelled(c)) return -2;
        ssize_t n = pwrite(fd, buf + done, (size_t)(len - done), (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;                 /* signal */
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (c && fr_dist_transfer_cancelled(c)) return -2;
                continue;
            }
            if (errno == ENOSPC || errno == ENOMEM) { /* retry like production */
                if (c && fr_dist_transfer_cancelled(c)) return -2;
                struct timespec ts = {0, 10000000}; nanosleep(&ts, NULL); continue;
            }
            return -1;                                    /* unrecoverable write error */
        }
        if (n == 0) return -1;                            /* no progress */
        done += (unsigned long)n;                         /* partial write */
    }
    return 0;
}

/* M0A checked arithmetic + capacity. No new synchronization subsystem. */

/* `off_t` for `pwrite()` is signed; reject unrepresentable offsets/len. */
static int fr_dist_off_t_ok(unsigned long off, unsigned long len) {
    /* `off_t` width may be < unsigned long; conservatively bound to INT64_MAX. */
    if (off > (unsigned long)INT64_MAX) return 0;
    if (len > (unsigned long)INT64_MAX) return 0;
    if (off > (unsigned long)INT64_MAX - len) return 0; /* off + len representable */
    return 1;
}

/* `i * Q` must not overflow unsigned long AND result+Q must stay representable. */
static int fr_dist_claim_off_ok(unsigned long i, unsigned long Q, unsigned long *raw_off_out) {
    unsigned long raw_off;
    if (Q == 0) return 0;
    if (i != 0 && Q > ULONG_MAX / i) return 0;      /* i*Q overflow */
    raw_off = i * Q;
    if (raw_off > ULONG_MAX - Q) return 0;          /* raw_off + Q overflow */
    if (!fr_dist_off_t_ok(raw_off, Q)) return 0;
    *raw_off_out = raw_off;
    return 1;
}

/* `want`/`raw_off + want` (fixed Q or known-total clamp) must be safe; len<=want<=Q. */
static int fr_dist_want_ok(unsigned long raw_off, unsigned long want, unsigned long Q) {
    if (want == 0 || want > Q) return 0;
    if (raw_off > ULONG_MAX - want) return 0;       /* raw_off + want overflow */
    if (!fr_dist_off_t_ok(raw_off, want)) return 0;
    return 1;
}

/* `raw_off + len` (actual acquired) must be representable. */
static int fr_dist_raw_end_ok(unsigned long raw_off, unsigned long len) {
    if (raw_off > ULONG_MAX - len) return 0;
    if (!fr_dist_off_t_ok(raw_off, len)) return 0;
    return 1;
}

/* `read` count `(size_t)(want - got)` and staging `Q` must be representable; Q != 0. */
static int fr_dist_size_ok(unsigned long Q) {
    if (Q == 0) return 0;
    if (Q > (unsigned long)SIZE_MAX) return 0;
    if (Q > (unsigned long)INT64_MAX) return 0;     /* pwrite/read length bound */
    return 1;
}

/* Claim-array capacity.
 * Known total: `ceil(total/Q) + 4 + num_executors`, checked (sized
 * files; attach arithmetic depends on absolute indices -- unchanged).
 * The num_executors slack is load-bearing: the executor loop checks
 * known-total EOF only AFTER a successful FAA, so each selected
 * executor can allocate one terminal out-of-range claim index before
 * breaking. With only the fixed +4 slack, L>4 logical shards (e.g.
 * 8 logical over 4 physical NUMA nodes) exhausted `capacity` while
 * still making that terminal allocation; fr_dist_alloc_claim then
 * returned FR_DIST_CLAIM_NONE, which the executor treats as a fatal
 * failure (fr_dist_fail), aborting both frontends. One slot per
 * executor makes the terminal allocation always addressable; the
 * existing raw_off >= total_known break then runs unchanged.
 * Unknown size (pipes/streams): a bounded RECYCLING WINDOW of
 * FR_DIST_CLAIM_WINDOW slots. The M0A finite hard cap it replaced
 * (1<<20 claims = 2 TiB at Q=2MiB, 256 GiB at Q=256KiB) aborted
 * hours-long pipe streams mid-flight -- at ~750 MB/s in ~49 min --
 * which is exactly the AI/ML training-data envelope this engine
 * targets. Window slots are safe to reuse once published (see
 * fr_dist_slot / alloc gate); sized files never enter window mode. */
#define FR_DIST_CLAIM_WINDOW 4096ul
static int fr_dist_capacity_compute(unsigned long total, unsigned long Q,
                                    int num_executors,
                                    unsigned long *capacity_out) {
    unsigned long claims = 0, capacity, slack = 4ul;
    if (Q == 0) return 0;
    if (!fr_dist_size_ok(Q)) return 0;
    if (total == ~0ul) {
        unsigned long w = FR_DIST_CLAIM_WINDOW;
        const char *_tw = getenv("FR_DIST_TEST_WINDOW");
        if (_tw && *_tw) {
            char *_e = NULL; unsigned long _v = strtoul(_tw, &_e, 10);
            if (_e != _tw && *_e == '\0' && _v >= 8ul && _v <= FR_DIST_CLAIM_WINDOW) w = _v;
        }
        *capacity_out = w;   /* window mode: exact fit, no slack */
        return 1;
    }
    {
        unsigned long full = total / Q, rem = total % Q;
        claims = full + (rem ? 1ul : 0ul);          /* ceil(total/Q) */
        if (full > ULONG_MAX - (rem ? 1ul : 0ul)) return 0;
    }
    if (num_executors < 0) return 0;
    if ((unsigned long)num_executors > ULONG_MAX - slack) return 0;
    slack += (unsigned long)num_executors;
    if (claims > ULONG_MAX - slack) return 0;       /* + slack overflow */
    capacity = claims + slack;
    if (capacity < 16ul) capacity = 16ul;
    /* allocation-size representability for every calloc */
    if (capacity > (unsigned long)SIZE_MAX / sizeof(int)) return 0;
    if (capacity > (unsigned long)SIZE_MAX / sizeof(unsigned long)) return 0;
    *capacity_out = capacity;
    return 1;
}

/* bounded FAA-equivalent claim allocation on existing `next_claim`. No wrap. No array touch. */
#define FR_DIST_CLAIM_NONE (~0ul)
static unsigned long fr_dist_alloc_claim(struct fr_dist_ctx *c) {
    unsigned long old = __atomic_load_n(&c->next_claim, __ATOMIC_SEQ_CST);
    for (;;) {
        if (c->claim_window) {
            /* Window gate: never allocate into a slot whose previous
             * occupant is unpublished. The H1 wait already keeps
             * next_claim-next_publish < ~36 << W, so this is a
             * fail-closed backstop, unreachable in healthy runs. */
            unsigned long mp = __atomic_load_n(&c->next_publish_mirror, __ATOMIC_SEQ_CST);
            if (old == ULONG_MAX) return FR_DIST_CLAIM_NONE;
            if (mp <= old && old - mp >= c->claim_window) return FR_DIST_CLAIM_NONE;
        } else if (old >= c->capacity || old == ULONG_MAX) {
            return FR_DIST_CLAIM_NONE; /* fail-closed; no OOB; no wrap */
        }
        unsigned long expected = old;
        if (__atomic_compare_exchange_n(&c->next_claim, &expected, old + 1ul,
                                        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return old;
        old = expected;
    }
}

/* Setup-failure diagnostic (rental-prep Track A): executor setup
   failures used to be silent (`return -1` -> status 1 with no
   message), which made a CI-container-only DPL failure
   undiagnosable from logs.  One line per failure, with the step
   and errno captured at the failure point. */
static int fr_dist_setup_fail(const char *step, int node, int phys, int err) {
    fprintf(stderr,
            "forkrun: DPL executor setup failed node=%d phys=%d step=%s "
            "errno=%d (%s)\n",
            node, phys, step, err, err ? strerror(err) : "n/a");
    return -1;
}

/* exactly-once thread-local NUMA policy + affinity. no mbind. no silent fallback.
   Track 3 NUMA-blind: skip BOTH placement syscalls (affinity +
   mempolicy) and record them as not applied (affinity_ok/mempolicy_ok
   stay 0, set_mempolicy_calls stays 0).  The thread keeps the
   caller's inherited affinity/policy -- blind mode imposes nothing
   and also relaxes nothing external (cpuset/cgroup limits set by the
   caller still bind, by inheritance). */
static int fr_dist_setup_node(struct fr_dist_ctx *c, int node, struct fr_dist_node_stat *st) {
    int phys = node;
    if (c->numa_blind) {
        if (node < 0 || node >= c->global_num_nodes) return -1;
        st->node = node; st->started = 1;
        return 0;
    }
#ifdef FR_DIST_TEST_STUB_SETUP
    /* test-only compile-time seam; NOT production; no NUMA syscalls; no physical-placement claim. */
    if (node < 0 || node >= c->global_num_nodes) return -1;
    st->node = node; st->affinity_ok = 1; st->mempolicy_ok = 1; st->set_mempolicy_calls = 1; st->started = 1;
    (void)phys; return 0;
#endif
    /* M1: global logical-node index space is `global_num_nodes`, NOT selected `c->num_nodes`.
       arbitrary valid subsets; resolve same logical node to physical via `g_logical_to_phys_map[node]`. */
    if (node < 0 || node >= c->global_num_nodes)
        return fr_dist_setup_fail("node-range", node, phys, EINVAL);
    if (g_logical_to_phys_map)
        phys = (int)g_logical_to_phys_map[node];
    if (phys < 0) return fr_dist_setup_fail("phys-negative", node, phys, EINVAL);
    /* Single-unsigned-long mask bound (review-4): nodes >= 64 cannot
     * be expressed; fail closed rather than silently binding empty. */
    if (phys >= (int)(sizeof(unsigned long) * 8))
        return fr_dist_setup_fail("phys-mask-range", node, phys, EINVAL);

    /* affinity once: node-local eligible CPUs ∩ original; readback; fail-closed */
    cpu_set_t orig, node_set, want;
    CPU_ZERO(&orig); CPU_ZERO(&node_set); CPU_ZERO(&want);
    if (sched_getaffinity(0, sizeof(orig), &orig) != 0)
        return fr_dist_setup_fail("sched_getaffinity(orig)", node, phys, errno);
    {
        char path[256]; snprintf(path, sizeof(path),
            "/sys/devices/system/node/node%d/cpulist", phys);
        int fd = open(path, O_RDONLY);
        if (fd < 0) return fr_dist_setup_fail("cpulist-open", node, phys, errno);
        char buf[1024] = {0}; ssize_t n = read(fd, buf, sizeof(buf) - 1); close(fd);
        if (n <= 0) return fr_dist_setup_fail("cpulist-read", node, phys, errno);
        char *p = buf;
        while (*p) {
            while (*p && !isdigit((unsigned char)*p)) p++;
            if (!*p) break;
            int a = (int)strtol(p, &p, 10), b = a;
            if (*p == '-') { p++; b = (int)strtol(p, &p, 10); }
            for (int cpu = a; cpu <= b; cpu++)
                if (cpu >= 0 && cpu < CPU_SETSIZE) CPU_SET(cpu, &node_set);
        }
    }
    int found = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++)
        if (CPU_ISSET(cpu, &orig) && CPU_ISSET(cpu, &node_set)) { CPU_SET(cpu, &want); found = 1; }
    if (!found) return fr_dist_setup_fail("no-eligible-cpu", node, phys, EINVAL); /* node ∩ original empty */
    if (sched_setaffinity(0, sizeof(want), &want) != 0)
        return fr_dist_setup_fail("sched_setaffinity(want)", node, phys, errno);
    cpu_set_t rb; CPU_ZERO(&rb);
    if (sched_getaffinity(0, sizeof(rb), &rb) != 0)
        return fr_dist_setup_fail("sched_getaffinity(readback)", node, phys, errno);
    /* R5-17.8: EXACT readback, not subset. After a successful
     * sched_setaffinity the kernel mask is exactly `want` (a stricter
     * cpuset restriction makes readback a proper subset -- also a
     * mismatch, caught by want\rb; extra bits mean something else
     * re-pinned this thread -- mismatch the other way). The old
     * want-subset-of-readback check waved both extra-bit cases
     * through as affinity_ok. */
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++)
        if (CPU_ISSET(cpu, &want) != CPU_ISSET(cpu, &rb))
            return fr_dist_setup_fail("affinity-readback-mismatch", node, phys, EINVAL);
    st->affinity_ok = 1;

    /* thread-local memory policy EXACTLY ONCE at startup; no per-claim; no mbind */
    unsigned long mask = 0;
    if (phys >= 0 && phys < (int)(sizeof(unsigned long) * 8)) mask = 1ul << phys;
    /* R5-17.2: maxnode must be 65, not 64. Kernel get_nodes() decrements
     * --maxnode before masking, so 64 clears bit 63 and node 63 could
     * never be bound; 65 decrements to 64 and still copies exactly one
     * unsigned long (BITS_TO_LONGS(64)==1) -- no over-read. Same for
     * get_mempolicy below (copy_nodes_to_user sizes from maxnode-1). */
    int rc = (int)syscall(__NR_set_mempolicy, MPOL_BIND, &mask, (unsigned long)(sizeof(unsigned long) * 8 + 1));
    st->set_mempolicy_calls++;
    if (rc != 0) {
        int e = errno;
        /* EPERM degradation (rental-prep Track A, CI-proven): Docker's
           default seccomp profile denies set_mempolicy with EPERM
           (podman's OCI profile allows it).  Memory-policy enforcement
           is an optimization, not a correctness requirement -- CPU
           affinity above still holds -- so EPERM degrades this
           executor to affinity-only placement, loudly logged and
           honestly recorded (mempolicy_ok stays 0 in the report).
           Every other errno stays fail-closed: EINVAL etc. are
           programming errors, not environment policy. */
        if (e == EPERM) {
            /* Gauntlet: degraded must be attestation-visible, not only
             * in the JSON report -- mode_code stays 1 (aware attempted)
             * while placement is in fact affinity-only. */
            if (g_state) __atomic_store_n(&g_state->dpl_launch_degraded, 1, __ATOMIC_RELAXED);
            fprintf(stderr,
                    "forkrun: DPL executor node=%d phys=%d: set_mempolicy "
                    "denied (EPERM) -- continuing without memory-policy "
                    "enforcement (affinity still applied)\n",
                    node, phys);
            return 0;
        }
        return fr_dist_setup_fail("set_mempolicy", node, phys, e);
    }
    st->mempolicy_ok = 1;
#ifdef __NR_get_mempolicy
    {
        int mode = -1; unsigned long outmask = 0; unsigned long maxnode = sizeof(unsigned long) * 8 + 1;   /* R5-17.2: see set path */
        /* readback policy established (NOT proof of physical page placement).
         * External review R1-F7/R2: compare the mask too, not only the
         * mode -- a policy bound to the WRONG node is a failure the
         * mode check alone would wave through. */
        if (syscall(__NR_get_mempolicy, &mode, &outmask, maxnode, 0 /*MPOL_F_NODE?*/, 0) == 0) {
            if (mode != MPOL_BIND) return fr_dist_setup_fail("get_mempolicy-mode", node, phys, EINVAL);
            if (outmask != mask) return fr_dist_setup_fail("get_mempolicy-mask", node, phys, EINVAL);
        }
        /* readback unavailable => not proof; successful set_mempolicy already required */
    }
#endif
    return 0;
}

#ifdef FR_DIST_TEST_CRASHPOINTS
/* G6 test-only admission observer (WO-NUMA-DPL-G6-COMBINED-PRESSURE-RESTART-1).
   Observation only: the stash below copies locals the live predicate call
   already loaded (and which branch it actually took); it never re-evaluates,
   feeds back, or alters a decision, a wait, or production state. Emits to
   $FR_DIST_TEST_ADMISSION_TRACE (one bounded write per record); env unset =
   one cached TLS check and no emission. Absent entirely without
   FR_DIST_TEST_CRASHPOINTS — no production build carries it. */
#include <stdarg.h>
#include <sys/syscall.h>
static __thread int fr_dist_adm_on = -1;
static __thread unsigned long fr_dist_adm_seq = 0;
static __thread int fr_dist_adm_qdeny = 0, fr_dist_adm_fvalid = 0,
    fr_dist_adm_fdeny = 0, fr_dist_adm_pinned = 0;
static __thread uint64_t fr_dist_adm_oldest = 0, fr_dist_adm_h = 0,
    fr_dist_adm_t = 0;
static __thread int64_t fr_dist_adm_qn = 0;
static __thread uint32_t fr_dist_adm_L = 0;
static int fr_dist_adm_enabled(void) {
    if (fr_dist_adm_on < 0) {
        const char *p = getenv("FR_DIST_TEST_ADMISSION_TRACE");
        fr_dist_adm_on = (p && p[0]) ? 1 : 0;
    }
    return fr_dist_adm_on;
}
static void fr_dist_adm_fmt(const char *event, const char *fmt, ...) {
    if (!fr_dist_adm_enabled()) return;
    const char *path = getenv("FR_DIST_TEST_ADMISSION_TRACE");
    char detail[900];
    va_list ap; va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    char buf[1400];
    int len = snprintf(buf, sizeof(buf),
        "FR_DIST_ADMISSION_TRACE_V1 event=%s pid=%d tid=%ld seq=%lu mono_ns=%lu %s\n",
        event, (int)getpid(), (long)syscall(SYS_gettid), fr_dist_adm_seq,
        (unsigned long)ts.tv_sec * 1000000000ul + (unsigned long)ts.tv_nsec,
        detail);
    if (len <= 0) return;
    size_t want = (size_t)len < sizeof(buf) ? (size_t)len : sizeof(buf) - 1;
    int fd;
    do { fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600); } while (fd < 0 && errno == EINTR);
    if (fd < 0) return;
    size_t off = 0;
    while (off < want) {
        ssize_t w;
        do { w = write(fd, buf + off, want - off); } while (w < 0 && errno == EINTR);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fd);
}
#endif /* FR_DIST_TEST_CRASHPOINTS (G6 observer) */

/* M3 production backpressure. Called WITHOUT holding c->mu. `evfd_chunk_done` is a wake HINT (EFD_SEMAPHORE,
   shared global); NOT a strict admission credit; recheck authoritative predicates after every wake. No `c->mu`/production
   lock across wait; no lost wakeup (check before wait; recheck after). No synthetic abort value as EOF. */
#define FR_DIST_META_HALF (META_RING_SIZE / 2)
/* -n line-limit stop condition (R5-02), mirroring production
 * NUMA_CHECK_SCANNERS_DONE (forkrun_ring.c): the scanners stop
 * consuming at the cutoff, so queue tails stop advancing and
 * admission would park forever. Two shapes: (a) all scanners
 * finished, (b) cutoff published and the publish frontier has
 * reached it. Checked at claim, turn-wait, capacity-wait and
 * commit points; on true, executors stop cleanly and the join
 * still publishes the ordinary EOF sentinel (frontends validate
 * sentinel==1 -- see fr_dist_publish_eof limit path). */
static int fr_dist_limit_reached(struct fr_dist_ctx *c) {
    if (!state || !g_state) return 0;
    if (atomic_load_relaxed(&state[0].cfg_limit) <= 0) return 0;
    int all_done = 1;
    for (int n = 0; n < c->global_num_nodes; n++) {
        if (!atomic_load_acquire(&state[n].scanner_finished)) { all_done = 0; break; }
    }
    if (all_done) return 1;
    uint64_t co = atomic_load_acquire(&g_state->limit_cutoff_major);
    if (co > 0) {
        /* Lock-free read (same mixed-access idiom as total_claims
         * loads below): this helper is called both with and without
         * c->mu held, so it must never lock. Compare against claims
         * ISSUED (next_claim), mirroring production's
         * `current_major >= _co` (ring.c NUMA_CHECK_SCANNERS_DONE):
         * next_publish can stall below co when admission blocks on
         * frozen tails -- issued claims are what ingest controls.
         * Parity is exact, no off-by-one: production's current_major
         * is the count of PUBLISHED majors and exits when it reaches
         * co (major co is never published); DPL's next_claim is the
         * count of ALLOCATED claims, so `issued >= co` means indices
         * 0..co-1 are allocated and claim co is never even read.
         * (The old `issued > co` allocated+read claim co and then
         * discarded it -- one extra quantum consumed from a pipe
         * past the limit. R5 completion review.) */
        uint64_t issued = __atomic_load_n(&c->next_claim, __ATOMIC_RELAXED);
        if (issued >= co) return 1;
    }
    return 0;
}

static int fr_dist_capacity_ok(struct fr_dist_ctx *c, int target, uint64_t major) {
    /* `Q_n = chunk_queue_head - chunk_queue_tail < current_buffer_limit`. */
    uint64_t h = __atomic_load_n(&state[target].chunk_queue_head, __ATOMIC_RELAXED);
    uint64_t t = __atomic_load_n(&state[target].chunk_queue_tail, __ATOMIC_ACQUIRE);
    int64_t Qn = (int64_t)(h - t);
    uint32_t L = __atomic_load_n(&state[0].chunk_buffer_limit, __ATOMIC_RELAXED);   /* production current_buffer_limit */
    if (L < 4) L = 4;   /* production floor min_buf>=4/default 4; scanner reads same */
#ifdef FR_DIST_TEST_CRASHPOINTS
    if (fr_dist_adm_enabled()) {
        fr_dist_adm_qdeny = (Qn >= (int64_t)L) ? 1 : 0;
        fr_dist_adm_fvalid = 0; fr_dist_adm_fdeny = 0; fr_dist_adm_pinned = 0;
        fr_dist_adm_oldest = major; fr_dist_adm_h = h; fr_dist_adm_t = t;
        fr_dist_adm_qn = Qn; fr_dist_adm_L = L;
    }
#endif
    /* G7A fix: deny iff Q_n >= current_buffer_limit — the ordinary
       ingest gate form (`(h-t) < limit`, forkrun_ring.c). A negative Q_n
       is a scanner over-claim reservation (tail fetch-added past head
       in the F15 race; the claiming scanner waits in meta-wait for
       ready to pass its slot). Denying publication there deadlocks:
       producer waits for tail progress, scanner waits for the publish
       that restores Q_n=0. Admitting it writes the very slot the
       over-claiming scanner reserved; F-NUMA1 below still bounds meta
       recycling independently. */
    if (Qn >= (int64_t)L) return 0;   /* Q_n < current_buffer_limit */
    /* F-NUMA1 P: `major < oldest + META_RING_SIZE/2`. `oldest=min(indexer_major,scan_claim_major)` over unfinished
       (`h > min(chunk_ready_head,chunk_queue_tail)`); per-node; `P` separate from Q_n/R/C/RING_SIZE. */
    int num_nodes = c->global_num_nodes;
    uint64_t oldest = major; bool pinned = false;
    for (int n = 0; n < num_nodes; n++) {
        uint64_t hn = __atomic_load_n(&state[n].chunk_queue_head, __ATOMIC_RELAXED);
        uint64_t rn = __atomic_load_n(&state[n].chunk_ready_head, __ATOMIC_ACQUIRE);
        uint64_t tn = __atomic_load_n(&state[n].chunk_queue_tail, __ATOMIC_RELAXED);
        uint64_t done = (rn < tn) ? rn : tn;
        if (hn > done) {
            uint64_t m = __atomic_load_n(&state[n].indexer_major, __ATOMIC_RELAXED);
            uint64_t s = __atomic_load_n(&state[n].scan_claim_major, __ATOMIC_RELAXED);
            uint64_t pin = (m < s) ? m : s;
            if (!pinned || pin < oldest) { oldest = pin; pinned = true; }
        }
    }
#ifdef FR_DIST_TEST_CRASHPOINTS
    if (fr_dist_adm_enabled()) {
        fr_dist_adm_fvalid = 1;
        fr_dist_adm_pinned = pinned ? 1 : 0;
        fr_dist_adm_oldest = oldest;
    }
#endif
    if (pinned && !(major < oldest + FR_DIST_META_HALF)) {
#ifdef FR_DIST_TEST_CRASHPOINTS
        if (fr_dist_adm_enabled()) fr_dist_adm_fdeny = 1;
#endif
        return 0;
    }
    return 1;
}

/* cancellation-aware `evfd_chunk_done` (+ private wake) wait; no timeout; no periodic; NOT holding c->mu. */
static int fr_dist_wait_capacity(struct fr_dist_ctx *c, int target, uint64_t major) {
    int eof_seen = 0;   /* R5-13: evfd_ingest_eof observed here; excluded from
                         * later polls in this call (never drained). */
    for (;;) {
        if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            atomic_load_relaxed(&state[0].emergency_abort)) return -1;
        /* R5-02: at the -n cutoff the scanners have stopped, so
         * queue tails never advance again. Majors below the cutoff
         * are the last consumable work: admit them without the
         * queue-depth predicate (the F-NUMA1 half bound still
         * applies via capacity_ok's second half -- checked by
         * falling through only when Qn is the blocker). */
        if (fr_dist_limit_reached(c)) {
            uint64_t co = atomic_load_acquire(&g_state->limit_cutoff_major);
            if (co == 0 || major < co) {
                /* sub-cutoff: only the lifetime bound can still deny */
                uint64_t oldest = major; int pinned = 0;
                for (int n = 0; n < c->global_num_nodes; n++) {
                    uint64_t hn = __atomic_load_n(&state[n].chunk_queue_head, __ATOMIC_RELAXED);
                    uint64_t rn = __atomic_load_n(&state[n].chunk_ready_head, __ATOMIC_ACQUIRE);
                    uint64_t tn = __atomic_load_n(&state[n].chunk_queue_tail, __ATOMIC_RELAXED);
                    uint64_t done = (rn < tn) ? rn : tn;
                    if (hn > done) {
                        uint64_t m = __atomic_load_n(&state[n].indexer_major, __ATOMIC_RELAXED);
                        uint64_t sc = __atomic_load_n(&state[n].scan_claim_major, __ATOMIC_RELAXED);
                        uint64_t pin = (m < sc) ? m : sc;
                        if (!pinned || pin < oldest) { oldest = pin; pinned = 1; }
                    }
                }
                if (!pinned || major < oldest + FR_DIST_META_HALF) return 0;
            } else {
                /* R5-02 race close: cutoff landed after the publish
                 * loop's top-of-loop check. Past-cutoff majors must
                 * never park here (tails are frozen). Distinct code
                 * so the walker breaks cleanly instead of cancelling. */
                return -2;
            }
        }
        if (fr_dist_capacity_ok(c, target, major)) {
#ifdef FR_DIST_TEST_CRASHPOINTS
            if (fr_dist_adm_enabled())
                fr_dist_adm_fmt("ADMISSION_PASS",
                    "target=%d major=%llu queue_result=PASS meta_evaluated=%d f_result=%s h=%llu t=%llu Qn=%lld L=%u pinned=%d oldest=%llu",
                    target, (unsigned long long)major,
                    fr_dist_adm_qdeny ? 0 : fr_dist_adm_fvalid,
                    fr_dist_adm_qdeny ? "SKIPPED" :
                    (fr_dist_adm_fdeny ? "DENY" : (fr_dist_adm_fvalid ? (fr_dist_adm_pinned ? "PASS" : "NOT_EVALUATED") : "NOT_REACHED")),
                    (unsigned long long)fr_dist_adm_h, (unsigned long long)fr_dist_adm_t,
                    (long long)fr_dist_adm_qn, (unsigned)fr_dist_adm_L,
                    fr_dist_adm_pinned, (unsigned long long)fr_dist_adm_oldest);
#endif
            return 0;
        }
#ifdef FR_DIST_TEST_CRASHPOINTS
        if (fr_dist_adm_enabled()) {
            fr_dist_adm_seq++;
            fr_dist_adm_fmt("ADMISSION_BLOCK",
                "target=%d major=%llu queue_result=%s meta_evaluated=%d f_result=%s reason=%s h=%llu t=%llu Qn=%lld L=%u pinned=%d oldest=%llu half=%llu",
                target, (unsigned long long)major,
                fr_dist_adm_qdeny ? "DENY" : "PASS",
                fr_dist_adm_qdeny ? 0 : fr_dist_adm_fvalid,
                fr_dist_adm_qdeny ? "SKIPPED" :
                (fr_dist_adm_fdeny ? "DENY" : (fr_dist_adm_fvalid ? (fr_dist_adm_pinned ? "PASS" : "NOT_EVALUATED") : "NOT_REACHED")),
                fr_dist_adm_qdeny ? "QUEUE_CAPACITY" : (fr_dist_adm_fdeny ? "FNUMA1" : "OTHER"),
                (unsigned long long)fr_dist_adm_h, (unsigned long long)fr_dist_adm_t,
                (long long)fr_dist_adm_qn, (unsigned)fr_dist_adm_L,
                fr_dist_adm_pinned, (unsigned long long)fr_dist_adm_oldest,
                (unsigned long long)FR_DIST_META_HALF);
        }
#endif
        int efd = evfd_chunk_done; int wr = c->wake_r; int np = 0; struct pollfd pf[3];
        int i_eof = -1, i_wake = -1;
        if (efd >= 0) { pf[np].fd=efd; pf[np].events=POLLIN; pf[np].revents=0; np++; }
        /* Record the wake slot explicitly (single-file review): the
         * previous pf[np-1] guess silently targeted the EOF fd once
         * the co-poll was added, deadening the wake-pipe drain. */
        if (wr >= 0) { i_wake = np; pf[np].fd=wr; pf[np].events=POLLIN; pf[np].revents=0; np++; }
        /* External-abort co-poll (parity-1, external review R2):
         * pull_fire_alarm blasts BOTH evfd_chunk_done and
         * evfd_ingest_eof, but the chunk_done token also fires for
         * ordinary progress -- and this loop DRAINS it on every wake
         * while scanning predecessors, so an abort blast arriving
         * with a progress wake can be consumed unseen (the abort
         * flag is then only rechecked after the predicates pass).
         * Co-polling evfd_ingest_eof gives the abort its own
         * channel; on abort we return WITHOUT draining it,
         * mirroring fr_dist_read_claim (scanner semantics
         * preserved). A non-abort token here cannot occur while
         * executors run (EOF is published only after join); never
         * drain it (R5-13) -- record, drop from this call's poll
         * set, and recheck defensively at loop top. */
        if (evfd_ingest_eof >= 0 && !eof_seen) { i_eof = np; pf[np].fd=evfd_ingest_eof; pf[np].events=POLLIN; pf[np].revents=0; np++; }
        if (np == 0) { /* no wakeup fd; can't block; but predicate recheck... no polling loop: recheck once */
            return fr_dist_capacity_ok(c, target, major) ? 0 : -1;
        }
#ifdef FR_DIST_TEST_CRASHPOINTS
        if (fr_dist_adm_enabled())
            fr_dist_adm_fmt("WAIT_ENTER",
                "target=%d major=%llu np=%d efd=%d wake_r=%d wait_function=poll timeout=-1",
                target, (unsigned long long)major, np, efd, wr);
#endif
        /* Bounded 50ms slices (single-file review): the predicates
         * can flip on indexer/scanner transitions that do not all
         * fire evfd_chunk_done, and multiple parked walkers all wake
         * on one semaphore token. A periodic recheck bounds both
         * (mirrors the cv_input 50ms parity-1 slices). Cancellation
         * still wakes instantly via the wake pipe / EOF blast. */
        int pr = poll(pf, (nfds_t)np, 50);
#ifdef FR_DIST_TEST_CRASHPOINTS
        {   /* capture errno before the emit can clobber it; restore after,
               so the original EINTR check below sees the poll's errno. */
            int _adm_errno = errno;
            if (fr_dist_adm_enabled())
                fr_dist_adm_fmt("WAIT_RETURN",
                    "target=%d major=%llu pr=%d errno=%d revents0=%d revents_last=%d token_readable=%d",
                    target, (unsigned long long)major, pr, pr < 0 ? _adm_errno : 0,
                    np > 0 ? pf[0].revents : 0, np > 0 ? pf[np - 1].revents : 0,
                    (efd >= 0 && np > 0 && (pf[0].revents & POLLIN)) ? 1 : 0);
            errno = _adm_errno;
        }
#endif
        if (pr < 0) { if (errno==EINTR) continue;
            /* Hard poll error (single-file review): wake everyone
             * before returning, else peers parked on cv/poll hang
             * until join reaps them one by one. */
            __atomic_store_n(&c->cancelled, 1, __ATOMIC_SEQ_CST);
            if (c->wake_w >= 0) { unsigned char b = 1; ssize_t _w = write(c->wake_w, &b, 1); (void)_w; }
            return -1; }
        /* cancellation before any further publication.
         * evfd_ingest_eof readable => external abort in flight:
         * return WITHOUT draining (parity-1). */
        if (i_eof >= 0 && (pf[i_eof].revents & POLLIN)) {
            if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
                __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
                atomic_load_relaxed(&state[0].emergency_abort)) return -1;
            eof_seen = 1;   /* R5-13: never drain; loop-top rechecks flags. */
        }
        if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            atomic_load_relaxed(&state[0].emergency_abort)) return -1;
        if (efd >= 0 && (pf[0].revents & POLLIN)) { uint64_t v; (void)sys_read(efd, &v, 8); }   /* hint; recheck */
        /* wake_r deliberately NOT drained (level-triggered; review-4). */
    }
}

/* reuse production ordered publication; no premature; reorder to claim order */
static void fr_dist_publish_locked(struct fr_dist_ctx *c, int num_nodes) {
    /* Single-flight (review-4): only one thread walks admission at a
     * time; others mark claim_done and return (the active walker
     * re-evaluates after every relock). Ends the admission herd in
     * which every done-executor parks on the same token. */
    if (c->publisher_active) return;
    c->publisher_active = 1;
    while (c->next_publish < c->total_claims && c->claim_done[fr_dist_slot(c, c->next_publish)]) {
        unsigned long i = c->next_publish;
        /* R5-02: never publish at/past the -n cutoff major: scanners
         * have stopped consuming there, tails freeze, and admission
         * for such a major parks forever (the pipe-arm hang). The
         * join clamps total_claims to next_publish and the EOF
         * sentinel lands here -- frontends validate sentinel==1,
         * not contiguity past the cutoff. Checked BEFORE admission
         * (mu held here; the capacity bypass below only ever admits
         * sub-cutoff majors). */
        if (__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED) ||
            fr_dist_limit_reached(c)) {
            uint64_t co = atomic_load_acquire(&g_state->limit_cutoff_major);
            if (co > 0 && (uint64_t)i >= co) {
                __atomic_store_n(&c->limit_reached, 1, __ATOMIC_RELAXED);
                break;   /* mu still held: loop-exit path below owns it */
            }
            if (co == 0) __atomic_store_n(&c->limit_reached, 1, __ATOMIC_RELAXED);
        }
        unsigned long raw_off = c->claim_off[fr_dist_slot(c, i)];
        unsigned long raw_len = c->claim_len[fr_dist_slot(c, i)];
        int target = c->claim_node[fr_dist_slot(c, i)];
        (void)num_nodes;
        /* M1: claim.target_node == actual writer logical node; NOT `i % num_nodes`; NO modulo.
           target is the selected logical node recorded by the executor that materialized claim i. */
        if (target < 0) { /* should not happen; fail closed. Wake
             * input-turn waiters too (cv_publish broadcast below does
             * not reach cv_input; single-file review). */
            __atomic_store_n(&c->cancelled, 1, __ATOMIC_SEQ_CST);
            if (c->wake_w >= 0) { unsigned char b = 1; ssize_t _w = write(c->wake_w, &b, 1); (void)_w; }
            pthread_cond_broadcast(&c->cv_input);
            break; }

        uint64_t major = i; /* production current_major == claim order */
        /* M3: queue admission BEFORE exposing new queue entry. NOT holding c->mu / production lock across wait.
           No later claim passes earlier blocked claim (ordered `next_publish`); concurrent executors can't reserve
           same `q_idx` (ordered `c->mu` + `chunk_queue_head` under ordered `next_publish`). Recheck after wake. */
        pthread_mutex_unlock(&c->mu);
        (void)fr_dist_crash_at(8);   /* test-only: at capacity wait entry */
        int cap_rc = fr_dist_wait_capacity(c, target, major);
        pthread_mutex_lock(&c->mu);
        if (cap_rc == -2) {   /* R5-02: past-cutoff major; stop cleanly */
            __atomic_store_n(&c->limit_reached, 1, __ATOMIC_RELAXED);
            break;
        }
        if (cap_rc != 0 ||
            __atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            atomic_load_relaxed(&state[0].emergency_abort)) {
            /* Wake peers before leaving (review-4): publishers parked
             * in wait_capacity / cv waits must not hang. */
            __atomic_store_n(&c->cancelled, 1, __ATOMIC_SEQ_CST);
            if (c->wake_w >= 0) { unsigned char b = 1; ssize_t _w = write(c->wake_w, &b, 1); (void)_w; }
            pthread_cond_broadcast(&c->cv_input);
            break; }
        /* recheck ordered + `claim_done` after unlock/relock. */
        if (c->next_publish != i || !c->claim_done[fr_dist_slot(c, i)]) { break; }
        if (!fr_dist_capacity_ok(c, target, major)) { /* spurious; re-loop */ continue; }

        struct ChunkMeta *meta = &g_state->meta_ring[major & META_RING_MASK];
        meta->raw_offset = raw_off;
        meta->raw_length = raw_len;
        meta->target_node = (uint32_t)target;
        meta->major_id = major;
        atomic_store_relaxed(&meta->actual_end, 0);
        atomic_store_relaxed(&meta->cum_lines, 0);

        (void)fr_dist_crash_at(9);   /* test-only: meta/slot written, before head */
        struct SharedState *t_state = &state[target];
        uint64_t q_idx = __atomic_load_n(&t_state->chunk_queue_head, __ATOMIC_RELAXED);
        t_state->chunk_queue[q_idx & META_RING_MASK] = major;
        __atomic_store_n(&t_state->chunk_queue_head, q_idx + 1, __ATOMIC_RELEASE);
        (void)fr_dist_crash_at(10);  /* test-only: head committed, before publish_idx */
#ifdef FR_DIST_TEST_CRASHPOINTS
        if (fr_dist_adm_enabled())
            fr_dist_adm_fmt("HEAD_PUBLISH",
                "target=%d major=%llu q_idx=%llu raw_len=%llu",
                target, (unsigned long long)major, (unsigned long long)q_idx,
                (unsigned long long)raw_len);
#endif
        __atomic_store_n(&g_state->ingest_publish_idx, major + 1, __ATOMIC_RELEASE);
        (void)fr_dist_crash_at(11);  /* test-only: publish_idx stored, before wake */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __atomic_fetch_add(&t_state->stats_chunks_assigned, 1, __ATOMIC_RELAXED);
        uint64_t w = __atomic_load_n(&t_state->indexer_waiters, __ATOMIC_RELAXED);
        if (w > 0 && evfd_indexer_arr && evfd_indexer_arr[target] >= 0) {
            uint64_t one = 1; sys_write(evfd_indexer_arr[target], &one, 8);
        }
        c->last_target = target;   /* ordinary last_target=target_node */
        /* Window mode: clear this slot's done flag at publish
         * completion -- after the recheck above (which re-reads it),
         * under mu, and before the mirror store below releases
         * allocators. Slot reuse (claim i+W allocates only after
         * mirror > i) then always observes done==0 until commit of
         * i+W sets it: the walker can never stale-read a previous
         * occupant's done=1 and republish its off/len/node. */
        if (c->claim_window) c->claim_done[fr_dist_slot(c, i)] = 0;
        /* Atomic store: executors sample next_publish outside c->mu
         * for the max_read_ahead diagnostic (TSan-visible race when
         * this was a plain write). Value and mutex ordering unchanged. */
        __atomic_store_n(&c->next_publish, c->next_publish + 1,
                         __ATOMIC_RELAXED);
        /* Window-mode alloc gate: release this claim's slot only AFTER
         * its contents have been consumed above (SEQ_CST store pairs
         * with the alloc-side mirror load). */
        __atomic_store_n(&c->next_publish_mirror,
                         __atomic_load_n(&c->next_publish, __ATOMIC_RELAXED),
                         __ATOMIC_SEQ_CST);
        /* H1 read-ahead window: wake alloc-waiters per advance, not
         * only at walk exit -- a long walk under a slow consumer must
         * release window slots as they open. */
        pthread_cond_broadcast(&c->cv_publish);
        c->published_count++;
        __atomic_fetch_add(&c->published_bytes, raw_len, __ATOMIC_RELAXED);
    }
    c->publisher_active = 0;
    pthread_cond_broadcast(&c->cv_publish);
    if (c->next_publish >= c->total_claims) pthread_cond_broadcast(&c->cv_done);
}

/* M4 production EOF. close admission -> drain admitted -> `next_publish==total_claims` -> ordinary sentinel.
   `meta_eof` raw_length=0; NOT a data claim; NOT abort `999999`. `c->mu` held; `evfd_chunk_done` for EOF-flush `<4`
   wait NOT under `c->mu`. `emergency_abort`. Sentinel after all data; before `ingest_eof_idx`/`evfd_ingest_eof`. */
static void fr_dist_publish_eof(struct fr_dist_ctx *c) {
    if (__atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) || atomic_load_relaxed(&state[0].emergency_abort)) return;
    /* R5-02: at the -n limit the scanners have stopped advancing
     * tails, so the h-t<4 flush below could park forever. The
     * sentinel is still published (frontends validate it); only
     * the flush wait is skipped. */
    int limit_eof = fr_dist_limit_reached(c);
    /* ordered publication frontier reached total_claims; no skipped earlier; `total_acquired==total_materialized`. */
    unsigned long current_major = c->next_publish;   /* == c->total_claims */
    /* ordinary production target_node_eof = last_target==-1 ? 0 : (last_target+1)%num_nodes; num_nodes=global. */
    int num_nodes = c->global_num_nodes; if (num_nodes < 1) num_nodes = 1;
    int target_node_eof = (c->last_target == -1) ? 0 : ((c->last_target + 1) % num_nodes);
    /* ordinary EOF flush `h - t < 4`, NOT `current_buffer_limit`; NOT holding c->mu across wait. */
    pthread_mutex_unlock(&c->mu);
    for (;;) {
        if (limit_eof) break;   /* R5-02: no flush wait at the limit */
        if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) || __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            atomic_load_relaxed(&state[0].emergency_abort)) break;
        uint64_t h = __atomic_load_n(&state[target_node_eof].chunk_queue_head, __ATOMIC_RELAXED);
        uint64_t t = __atomic_load_n(&state[target_node_eof].chunk_queue_tail, __ATOMIC_ACQUIRE);
        if ((int64_t)(h - t) < 4) break;
        /* Co-poll the abort channel + bounded slices (review-4:
         * unbounded poll(-1) here could park EOF publication while
         * an abort lands and no chunk_done token ever fires). */
        int efd = evfd_chunk_done; int wr = c->wake_r; int np = 0; struct pollfd pf[3];
        int i_eof = -1;
        if (efd >= 0) { pf[np].fd=efd; pf[np].events=POLLIN; pf[np].revents=0; np++; }
        if (wr >= 0) { pf[np].fd=wr; pf[np].events=POLLIN; pf[np].revents=0; np++; }
        if (evfd_ingest_eof >= 0) { i_eof = np; pf[np].fd=evfd_ingest_eof; pf[np].events=POLLIN; pf[np].revents=0; np++; }
        if (np == 0) break;
        int pr = poll(pf, (nfds_t)np, 50);
        if (pr < 0) { if (errno==EINTR) continue;
            /* R5-17.4: hard poll error is NOT flush satisfaction. The old
             * break fell through to sentinel publication, attesting a
             * complete EOF flush that never happened. Fail closed:
             * fr_dist_fail wakes peers; the post-loop failed check then
             * returns without publishing the sentinel. (mu is not held
             * here -- it was released before this loop.) */
            fprintf(stderr, "forkrun: DPL EOF flush poll failed: %s\n", strerror(errno));
            fr_dist_fail(c);
            break; }
        if (i_eof >= 0 && (pf[i_eof].revents & POLLIN)) break;   /* abort: loop-top checks decide */
        if (efd >= 0 && (pf[0].revents & POLLIN)) { uint64_t v; (void)sys_read(efd,&v,8); }
        /* wake_r not drained (level-triggered). */
    }
    pthread_mutex_lock(&c->mu);
    if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) || atomic_load_relaxed(&state[0].emergency_abort)) return;

    uint64_t major = current_major;   /* production `current_major`; then `current_major++`. */
    struct ChunkMeta *meta_eof = &g_state->meta_ring[major & META_RING_MASK];
    meta_eof->raw_offset = c->total_acquired;   /* current_offset; raw_off+raw_len; total_acquired==total_materialized */   /* end-of-stream byte offset; raw_length=0 */
    meta_eof->raw_length = 0;                   /* EOF sentinel; NOT a data claim. */
    meta_eof->target_node = (uint32_t)target_node_eof;
    meta_eof->major_id = major;
    atomic_store_relaxed(&meta_eof->actual_end, 0);
    atomic_store_relaxed(&meta_eof->cum_lines, 0);
    (void)fr_dist_crash_at(17);   /* test-only: sentinel meta written, before head */

    struct SharedState *t_state_eof = &state[target_node_eof];
    uint64_t q_idx_eof = __atomic_load_n(&t_state_eof->chunk_queue_head, __ATOMIC_RELAXED);
    t_state_eof->chunk_queue[q_idx_eof & META_RING_MASK] = major;
    __atomic_store_n(&t_state_eof->chunk_queue_head, q_idx_eof + 1, __ATOMIC_RELEASE);
    (void)fr_dist_crash_at(18);   /* test-only: sentinel head committed */
    __atomic_store_n(&g_state->ingest_publish_idx, major + 1, __ATOMIC_RELEASE);
    (void)fr_dist_crash_at(19);   /* test-only: publish_idx stored, before eof_idx */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_fetch_add(&t_state_eof->stats_chunks_assigned, 1, __ATOMIC_RELAXED);
    uint64_t w_eof = __atomic_load_n(&t_state_eof->indexer_waiters, __ATOMIC_RELAXED);
    if (w_eof > 0 && evfd_indexer_arr && evfd_indexer_arr[target_node_eof] >= 0) {
        uint64_t v = w_eof; sys_write(evfd_indexer_arr[target_node_eof], &v, 8);
    }
    /* current_major++; ingest_eof_idx=current_major; evfd_ingest_eof `999999`. NOT successful `evfd_chunk_done 999999`.
       ordinary `ring_numa_ingest_main` does NOT set ingest_complete/scanner_finished/global_eof (scanner owns those);
       not declaring downstream completion. */
    uint64_t cur = major + 1;
    __atomic_store_n(&g_state->ingest_eof_idx, cur, __ATOMIC_RELEASE);
    (void)fr_dist_crash_at(20);   /* test-only: eof_idx stored, before blast */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t blast = 999999;
    if (evfd_ingest_eof >= 0) sys_write(evfd_ingest_eof, &blast, 8);
    (void)fr_dist_crash_at(21);   /* test-only: blast done, before clean exit */
#ifdef FR_DIST_TEST_CRASHPOINTS
    if (fr_dist_adm_enabled())
        fr_dist_adm_fmt("EOF_PUBLISH",
            "target=%d major=%llu eof_idx=%llu total_claims=%lu",
            target_node_eof, (unsigned long long)major, (unsigned long long)cur,
            c->total_claims);
#endif
    /* NOTE: no synthetic `evfd_chunk_done` success token. */
}

/* G1 pure frontier reconciliation (no globals, no locks): given a snapshot of
   per-global-node chunk_queue_head values, ingest_publish_idx, the raw
   ingest_eof_idx word (~0 = unposted) and the terminal published entry's
   metadata/queue snapshot, derive the exact published data-claim frontier.
   The per-node head release store is the publication commit (fr_dist_publish_locked);
   ingest_publish_idx legitimately lags it by at most one entry. Returns 0 when
   the snapshot is a reachable publication state, -1 otherwise (fail closed:
   callers must not repair or normalize inconsistent state). Shared verbatim by
   the production accessor (ring_dpl_frontier_main in forkrun_ring.c) and the
   deterministic unit tests — one algorithm, one implementation. */
struct fr_dpl_frontier_term {
    uint64_t raw_length;    /* meta_ring[terminal].raw_length (0 iff sentinel) */
    uint64_t major_id;      /* meta_ring[terminal].major_id */
    uint32_t target_node;   /* meta_ring[terminal].target_node */
    uint64_t queue_major;   /* major stored in the terminal queue slot */
    int queue_node;         /* global node whose queue holds the terminal slot last */
};

static int fr_dpl_frontier_reconcile(int global_nodes, const uint64_t *heads,
                                     uint64_t publish_idx, uint64_t eof_idx_raw,
                                     const struct fr_dpl_frontier_term *term,
                                     uint64_t *out_queue_items,
                                     uint64_t *out_data_frontier,
                                     int *out_sentinel,
                                     uint64_t *out_sentinel_major,
                                     uint64_t *out_lag)
{
    if (!heads || !out_queue_items || !out_data_frontier || !out_sentinel ||
        !out_sentinel_major || !out_lag)
        return -1;
    if (global_nodes < 1 || global_nodes > FR_DIST_MAX_NODES)
        return -1;
    uint64_t H = 0;
    for (int n = 0; n < global_nodes; n++) {
        if (heads[n] > UINT64_MAX - H) return -1;   /* checked sum */
        H += heads[n];
    }
    if (publish_idx > H) return -1;                 /* index ahead of heads */
    uint64_t lag = H - publish_idx;
    if (lag > 1) return -1;                         /* only the one-store window */
    const int eof_unposted = (eof_idx_raw == ~(uint64_t)0);
    int sentinel = 0;
    uint64_t sentinel_major = 0;
    if (H == 0) {
        if (term != NULL) return -1;
        if (!eof_unposted) return -1;               /* EOF posted with no sentinel */
    } else {
        if (term == NULL) return -1;
        uint64_t M = H - 1;                          /* terminal published major */
        if (term->major_id != M || term->queue_major != M) return -1;
        if (term->queue_node < 0 || term->queue_node >= global_nodes) return -1;
        if (heads[term->queue_node] == 0) return -1;
        if (term->target_node != (uint32_t)term->queue_node) return -1;
        if (term->raw_length == 0) {                 /* EOF sentinel (data never len 0) */
            sentinel = 1;
            sentinel_major = M;
        }
    }
    if (!eof_unposted) {
        if (!sentinel) return -1;                    /* EOF index without sentinel */
        if (eof_idx_raw != sentinel_major + 1) return -1;
    }
    *out_queue_items = H;
    *out_data_frontier = sentinel ? H - 1 : H;
    *out_sentinel = sentinel;
    *out_sentinel_major = sentinel_major;
    *out_lag = lag;
    return 0;
}

/* G2 pure attach derivation (no globals): from a validated G1 frontier
   snapshot plus the final published data claim's metadata, derive the byte
   frontier B and restart baselines. `data_meta` is NULL iff P==0.
   Rejects: offset discontinuity, length outside (0,Q], B beyond source,
   partial-final inconsistency (len<Q but B != total). */
struct fr_dpl_attach_meta {
    uint64_t raw_offset;
    uint64_t raw_length;
    uint64_t major_id;
    uint32_t target_node;
};

static int fr_dpl_attach_derive(unsigned long Q, unsigned long total,
                                uint64_t P, int sentinel,
                                const struct fr_dpl_attach_meta *data_meta,
                                const int *selected, int n_selected,
                                unsigned long *out_B, int *out_last_target)
{
    if (!out_B || !out_last_target || Q == 0) return -1;
    if (P == 0) {
        if (data_meta != NULL) return -1;
        *out_B = 0; *out_last_target = -1; return 0;
    }
    (void)sentinel;
    if (data_meta == NULL) return -1;
    uint64_t M = P - 1;
    if (data_meta->major_id != M) return -1;
    if (M != 0 && Q > UINT64_MAX / M) return -1;
    uint64_t expect_off = M * (uint64_t)Q;
    if (data_meta->raw_offset != expect_off) return -1;
    if (data_meta->raw_length == 0 || data_meta->raw_length > (uint64_t)Q) return -1;
    if (data_meta->raw_length > UINT64_MAX - data_meta->raw_offset) return -1;
    uint64_t B = data_meta->raw_offset + data_meta->raw_length;
    if (B > (uint64_t)total) return -1;
    if (data_meta->raw_length < (uint64_t)Q && B != (uint64_t)total) return -1;
    int known = 0;
    for (int k = 0; k < n_selected; k++)
        if (selected[k] == (int)data_meta->target_node) known = 1;
    if (!known) return -1;
    *out_B = (unsigned long)B;
    *out_last_target = (int)data_meta->target_node;
    return 0;
}

#ifdef FR_DIST_TEST_CRASHPOINTS
#include <signal.h>
static int fr_dist_crash_at(int n) {
    const char *e = getenv("FR_DIST_CRASH_AT");
    if (!e || !e[0]) return 0;
    char *end = NULL; long v = strtol(e, &end, 10);
    return (end != e && v == n) ? (raise(SIGSTOP), 1) : 0;
}
#endif

struct fr_dist_worker { struct fr_dist_ctx *c; int node; struct fr_dist_node_stat *st; };

/* Cancellation check shared by the transfer loops (no c->mu held). */
static int fr_dist_transfer_cancelled(struct fr_dist_ctx *c) {
    return __atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
           __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
           atomic_load_relaxed(&state[0].emergency_abort);
}

/* pread the full range [off, off+len) into buf; short only at EOF.
   Returns bytes read (<=len), -1 on error, FR_DIST_READ_CANCELLED. */
static long fr_dist_pread_full_at(struct fr_dist_ctx *c, unsigned char *buf,
                                  unsigned long len, unsigned long off) {
    unsigned long done = 0;
    while (done < len) {
        if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
        ssize_t n = pread(c->infd, buf + done, (size_t)(len - done),
                          (off_t)(off + done));
        if (n > 0) { done += (unsigned long)n; continue; }
        if (n == 0) break;                          /* EOF */
        if (errno == EINTR) continue;
        return -1;
    }
    return (long)done;
}

/* Drain-and-discard the per-executor splice pipe (external review
 * F2, 2026-12-18): after a second-leg splice failure mid-slice, the
 * pipe can still hold bytes that were spliced OUT of the source but
 * never reached the memfd. The fallback preads the same range from
 * the file, so those bytes are redundant -- but if left in the pipe,
 * the next chunk's pipe->memfd splice drains them at the NEXT
 * chunk's offset (silent corruption), and a full pipe can block the
 * next file->pipe splice forever. Every fallback exit from a
 * started slice must pass through here first. The pipe is
 * non-blocking on neither end is guaranteed, but a blocking read
 * here cannot hang: this thread is the pipe's only writer and the
 * residue was just written by it; FIONREAD bounds the loop. */
static int fr_dist_drain_pipe(int pipe_rd) {
    /* Returns 0 iff the pipe is verifiably empty afterwards
     * (review-4: FIONREAD failure must not silently pass).
     *
     * R5-17.3 ownership proof (why the FIONREAD/read loop is safe):
     * the pipe pair is created inside fr_dist_executor, AFTER every
     * fork of this run (executor pthreads are spawned last, in the
     * ingest main), so no other process ever inherits either end.
     * Within the process, exactly ONE thread -- the owning executor
     * -- ever splices into pipe_wr (leg 1, serialized by splice_mu
     * only because executors share the SOURCE, not the pipe) or
     * reads pipe_rd (leg 2, and this drain). The drain is called
     * from that same thread's leg-2 failure path, sequentially --
     * no leg-1 splice can be in flight. Therefore FIONREAD's avail
     * count can decrease ONLY by our own reads below, and a
     * blocking read(len<=avail) on a pipe with avail>0 bytes
     * present returns >0 without blocking (pipe semantics: a read
     * returns as soon as any data is available). No other reader
     * can steal bytes between FIONREAD and read; no writer can
     * add bytes during the drain. The final-empty check after the
     * try loop is defense-in-depth: should that proof ever stop
     * holding, exhausting the tries now fails closed instead of
     * the old unverified `return 0`. */
    if (pipe_rd < 0) return 0;
    unsigned char discard[65536];
    for (int tries = 0; tries < 4; tries++) {
        int avail = 0;
        if (ioctl(pipe_rd, FIONREAD, &avail) != 0) return -1;
        if (avail == 0) return 0;
        while (avail > 0) {
            ssize_t n = read(pipe_rd, discard,
                             (size_t)(avail < (int)sizeof(discard)
                                          ? avail : (int)sizeof(discard)));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            avail -= (int)n;
        }
        if (avail > 0) return -1;
    }
    /* R5-17.3: explicit final-empty verification -- never return 0
     * on an unverified pipe. */
    {
        int avail = -1;
        if (ioctl(pipe_rd, FIONREAD, &avail) != 0) return -1;
        return avail == 0 ? 0 : -1;
    }
}

/* Zero-copy chunk transfer (regular files), house ladder mirroring
   ring_copy_main: copy_file_range -> double-splice (file->pipe->
   memfd via a per-executor pipe) -> pread/pwrite.  copy_file_range
   is the least portable rung (EXDEV/EOPNOTSUPP/EINVAL across
   filesystems), so each rung latches off run-wide on first refusal
   and the chunk falls through to the next; ENOSPC/ENOMEM retries
   with a fallow-reclaim sleep, exactly as the ring copy loops do.
   A mid-transfer failure at any rung resumes the tail via pread
   into staging so the descriptor-commit tail can pwrite it.
   *copied_out = bytes already resident in the memfd (== got on the
   pure CFR/splice paths; < got when a pread tail remains for the
   pwrite step; 0 on the pure pread path).  Returns got (<=want;
   short only at EOF), -1 on hard error, FR_DIST_READ_CANCELLED. */
static long fr_dist_transfer_chunk(struct fr_dist_ctx *c, unsigned char *staging,
                                   unsigned long raw_off, unsigned long want,
                                   int pipe_rd, int pipe_wr,
                                   unsigned long *copied_out) {
    *copied_out = 0;
    unsigned long done = 0;
    /* Rung 1: copy_file_range, <=8MiB slices, explicit offsets.
     * Source offset includes inherited base; destination (memfd)
     * offset does not -- raw_off is memfd-space. */
    if (!__atomic_load_n(&c->no_copy_range, __ATOMIC_ACQUIRE)) {
        loff_t soff = (loff_t)(raw_off + c->src_base), doff = (loff_t)raw_off;
        int fallback = 0;
        while (done < want) {
            if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
            unsigned long slice = want - done;
            if (slice > (8ul << 20)) slice = 8ul << 20;
            ssize_t n = (ssize_t)syscall(SYS_copy_file_range, c->infd, &soff,
                                         c->outfd, &doff, (size_t)slice, 0u);
            if (n > 0) { done += (unsigned long)n; continue; }
            if (n == 0) break;                      /* EOF (or truncated source:
                                                     * pread tail + commit invariant
                                                     * arbitrate; see executor) */
            if (errno == EINTR) continue;
            if (errno == ENOSPC || errno == ENOMEM) {
                if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
                struct timespec ts = {0, 10000000};
                nanosleep(&ts, NULL);               /* fallow reclaim */
                continue;
            }
            if (errno == EXDEV || errno == EOPNOTSUPP ||
                errno == EINVAL || errno == ENOSYS) {
                /* R5-17.6: latch on RECOGNIZED refusal even after partial
                 * progress -- the old done==0 gate retried CFR on every
                 * later chunk (serve-prefix-then-fail repeatedly) and let
                 * the report over-credit CFR. Bytes already moved stay
                 * moved; the tail resumes below. */
                __atomic_store_n(&c->no_copy_range, 1, __ATOMIC_RELEASE);
                fallback = 1;
                break;
            }
            if (done == 0) return -1;
            fallback = 1;                           /* resume tail below */
            break;
        }
        if (!fallback) {
            if (done > 0) { __atomic_fetch_add(&c->zc_cfr_chunks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_cfr_bytes, done, __ATOMIC_ACQ_REL); }
            *copied_out = done; return (long)done;
        }
        if (done < want && fallback && done == 0) {
            /* fall through to rung 2 with done==0 */
        } else if (done == want) {
            __atomic_fetch_add(&c->zc_cfr_chunks, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->zc_cfr_bytes, done, __ATOMIC_ACQ_REL);
            *copied_out = done; return (long)done;
        }
        /* mid-transfer fallback: resume tail via pread (rung 3 logic) */
        if (done > 0) {
            long tail = fr_dist_pread_full_at(c, staging, want - done,
                                              raw_off + done + c->src_base);
            if (tail < 0) return tail == FR_DIST_READ_CANCELLED ? tail : -1;
            *copied_out = done;
            /* R1-F6: CFR served a prefix of this chunk; the report's
             * chunk counters are per-rung-served, so credit the
             * partial CFR service as well as the fallback. */
            __atomic_fetch_add(&c->zc_cfr_chunks, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->zc_cfr_bytes, done, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->zc_fallbacks, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->zc_fallback_bytes, (unsigned long)tail, __ATOMIC_ACQ_REL);
            return (long)(done + (unsigned long)tail);
        }
    }
    /* Rung 2: double-splice through the per-executor pipe (<=1MiB
       slices to respect pipe capacity). */
    if (pipe_rd >= 0 && !__atomic_load_n(&c->no_splice, __ATOMIC_ACQUIRE)) {
        loff_t soff = (loff_t)(raw_off + done + c->src_base), doff = (loff_t)(raw_off + done);
        int fallback = 0;
        while (done < want) {
            if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
            unsigned long slice = want - done;
            if (slice > (1ul << 20)) slice = 1ul << 20;
            pthread_mutex_lock(&c->splice_mu);
            ssize_t n1 = splice(c->infd, &soff, pipe_wr, NULL, slice, 0);
            pthread_mutex_unlock(&c->splice_mu);
            if (n1 > 0) {
                unsigned long pushed = 0;
                while (pushed < (unsigned long)n1) {
                    ssize_t n2 = splice(pipe_rd, NULL, c->outfd, &doff,
                                        (size_t)n1 - pushed, 0);
                    if (n2 > 0) { pushed += (unsigned long)n2; continue; }
                    if (n2 < 0 && errno == EINTR) continue;
                    if (n2 < 0 && (errno == ENOSPC || errno == ENOMEM)) {
                        if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
                        struct timespec ts = {0, 10000000};
                        nanosleep(&ts, NULL);
                        continue;
                    }
                    /* Second-leg failure with n1-pushed residue in the
                     * pipe: discard it before any reuse (F2). The
                     * pread tail below re-reads the same range.
                     * Latch run-wide (review-4): a broken second leg
                     * must not be retried by every later chunk. */
                    if (fr_dist_drain_pipe(pipe_rd) != 0) return -1;
                    __atomic_store_n(&c->no_splice, 1, __ATOMIC_RELEASE);
                    fallback = 1; break;
                }
                if (fallback) break;
                done += (unsigned long)n1;
                continue;
            }
            if (n1 == 0) break;                     /* EOF */
            if (errno == EINTR) continue;
            if (errno == ENOSPC || errno == ENOMEM) {
                if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
                struct timespec ts = {0, 10000000};
                nanosleep(&ts, NULL);
                continue;
            }
            if (errno == EINVAL || errno == ENOSYS ||
                errno == EOPNOTSUPP) {
                /* R5-17.6: latch on recognized refusal regardless of
                 * partial progress (see rung 1). */
                __atomic_store_n(&c->no_splice, 1, __ATOMIC_RELEASE);
                fallback = 1;
                break;
            }
            if (done == 0) return -1;
            fallback = 1;
            break;
        }
        if (!fallback) {
            if (done > 0) { __atomic_fetch_add(&c->zc_splice_chunks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_splice_bytes, done, __ATOMIC_ACQ_REL); }
            *copied_out = done; return (long)done;
        }
        if (done == want) {
            __atomic_fetch_add(&c->zc_splice_chunks, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->zc_splice_bytes, done, __ATOMIC_ACQ_REL);
            *copied_out = done; return (long)done;
        }
        /* transfer stopped early (EOF shortfall or rung refusal):
           try to complete the tail via pread when bytes remain and
           the stop was not EOF-at-want.  A short read here is the
           same EOF-tail semantics as the read path. */
        if (done < want) {
            long tail = fr_dist_pread_full_at(c, staging, want - done,
                                              raw_off + done + c->src_base);
            if (tail < 0) return tail == FR_DIST_READ_CANCELLED ? tail : -1;
            *copied_out = done;
            /* R1-F6: splice served a prefix; credit it alongside the
             * pread tail so mixed chunks are visible as such. */
            if (done > 0) { __atomic_fetch_add(&c->zc_splice_chunks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_splice_bytes, done, __ATOMIC_ACQ_REL); }
            __atomic_fetch_add(&c->zc_fallbacks, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->zc_fallback_bytes, (unsigned long)tail, __ATOMIC_ACQ_REL);
            return (long)(done + (unsigned long)tail);
        }
    }
    /* Rung 3: pread into staging (commit tail pwrites it). */
    {
        long got = fr_dist_pread_full_at(c, staging, want, raw_off + c->src_base);
        if (got >= 0) { __atomic_fetch_add(&c->zc_fallbacks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_fallback_bytes, (unsigned long)got, __ATOMIC_ACQ_REL); }
        return got;
    }
}

/* Zero-copy PIPE path: DOUBLE-splice primary (pipe -> per-executor
 * pipe -> memfd), direct single-splice as refusal fallback.
 *
 * Order flipped 2026-12-22 on spot-check evidence: at HEAD the
 * direct form (owner request + review-4) measures 17-19% SLOWER
 * than the forced double-splice backup under the Dec-14 matrix
 * shape (thread-fed 1GiB discard: 1312 vs 1559 MB/s @4w14), and
 * loses 8/8 pairings in the verbatim matrix rerun where
 * double-splice won 7/8 in Dec 14. Mechanism: leg-1 pipe->pipe
 * splice is zero-copy buffer steering into a 1MiB private pipe --
 * the producer's pipe drains at steering speed and bursts land
 * without a copy handshake; leg-2 then does the single
 * splice_write copy to memfd. Direct splice polls + copies per
 * <=1MiB slice, turn-held, producer stalled during every copy.
 * (Slice-size enlargement changed nothing -- 1316 vs 1312 -- so
 * the gap is structural, not syscall count.) The F1 residue
 * class (bytes stranded in the middle pipe on leg-2 failure) is
 * handled by the recover-into-staging path below, as it was when
 * double-splice was the only rung.
 *
 * The caller holds input_turn (serialized acquisition), so this is
 * single-splicer by construction -- no splice_mu needed here.
 * Polls mirror fr_dist_read_claim's wake set (without draining
 * wake_r -- level-triggered, review-4). Slices cap at 1MiB
 * regardless of any pipe sizing (direct splice has no
 * intermediate capacity constraint; the cap bounds
 * abort-interrupt latency per syscall).
 * Returns got (<=want; short only at EOF), -1, or CANCELLED. */
static long fr_dist_transfer_pipe_chunk(struct fr_dist_ctx *c,
                                        unsigned char *staging,
                                        unsigned long raw_off,
                                        unsigned long want,
                                        int pipe_rd, int pipe_wr,
                                        unsigned long *copied_out) {
    *copied_out = 0;
    if (__atomic_load_n(&c->no_splice, __ATOMIC_ACQUIRE)) {
        long got = fr_dist_read_claim(c, staging, want);
        if (got >= 0) { __atomic_fetch_add(&c->zc_fallbacks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_fallback_bytes, (unsigned long)got, __ATOMIC_ACQ_REL); }
        return got;
    }
    unsigned long done = 0;
    int eof_seen = 0;   /* R5-13: evfd_ingest_eof observed here; excluded from
                         * later polls in this call (never drained). */
    loff_t doff = (loff_t)raw_off;
    /* Rung flip (see header): with a private pair available, steer
     * every iteration through the double-splice backup block below
     * by presetting the sticky direct_refused flag -- the synthetic
     * EINVAL then routes here per iteration exactly as a genuine
     * refusal does. Direct splice remains as the leg-1-refusal
     * fallback inside that block. Without a pair, direct stays
     * primary (pipe_rd/pipe_wr < 0 only when pipe2 failed). */
    if (pipe_rd >= 0 && pipe_wr >= 0)
        __atomic_store_n(&c->direct_refused, 1, __ATOMIC_RELEASE);
    while (done < want) {
        if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
        struct pollfd pf[3]; int np = 0;
        pf[np].fd = c->infd; pf[np].events = POLLIN | POLLPRI | POLLHUP | POLLERR; np++;
        int i_wake = -1, i_eof = -1;
        if (c->wake_r >= 0) { i_wake = np; pf[np].fd = c->wake_r; pf[np].events = POLLIN; np++; }
        if (evfd_ingest_eof >= 0 && !eof_seen) { i_eof = np; pf[np].fd = evfd_ingest_eof; pf[np].events = POLLIN; np++; }
        /* Bounded 50ms slices: a trickling producer (POLLIN with
         * <slice bytes, SPLICE_F_NONBLOCK -> EAGAIN) re-polls here
         * instead of spinning; wake latency stays prompt via the
         * level-triggered wake_r (never drained: review-4 race). */
        int pr = poll(pf, (nfds_t)np, 50);
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
        if (i_wake >= 0 && (pf[i_wake].revents & POLLIN)) continue;   /* recheck at loop top */
        if (i_eof >= 0 && (pf[i_eof].revents & POLLIN)) {
            if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
            eof_seen = 1;   /* R5-13: never drain; loop-top rechecks state. */
            continue;
        }
        if (!(pf[0].revents & (POLLIN | POLLPRI | POLLHUP | POLLERR))) continue;
        unsigned long slice = want - done;
        if (slice > (1ul << 20)) slice = 1ul << 20;
        /* Blocking direct splice: the poll above established
         * readability; blocking mode moves min(available, slice)
         * and returns -- no EAGAIN spin, no stranded bytes. */
        ssize_t n1;
        if (__atomic_load_n(&c->direct_refused, __ATOMIC_ACQUIRE)) {
            errno = EINVAL;
            n1 = -1;
        } else {
            n1 = splice(c->infd, NULL, c->outfd, &doff, slice, 0);
        }
        if (n1 > 0) {
            done += (unsigned long)n1;
            continue;
        }
        if (n1 == 0) break;                         /* EOF: writer closed */
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        /* R5-06: O_NONBLOCK source pipes return EAGAIN from splice
         * despite the readiness poll (another consumer class, or
         * the poll raced the writer). Retry via the bounded poll
         * above instead of hard-failing (INVARIANTS Sec.13). */
        if (errno == ENOSPC || errno == ENOMEM) {
            if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
            struct timespec ts = {0, 10000000};
            nanosleep(&ts, NULL);                   /* fallow reclaim */
            continue;
        }
        if (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP) {
            /* Direct splice refused this fd pair (owner-suggested
             * ladder: direct first, double-splice backup). Some
             * fd-type combos refuse direct splice while both legs
             * work individually. Try ONE double-splice slice through
             * the private pipe; on any failure there, fall back to
             * read_claim for the tail (unmoved bytes are still in
             * the source; in-pipe residue is drained-and-verified).
             * direct_refused is sticky for the run even when the
             * backup serves: direct will refuse again next chunk. */
            __atomic_store_n(&c->direct_refused, 1, __ATOMIC_RELEASE);
            if (pipe_rd >= 0 && pipe_wr >= 0) {
                ssize_t m1 = splice(c->infd, NULL, pipe_wr, NULL, slice,
                                    SPLICE_F_NONBLOCK);
                if (m1 > 0) {
                    unsigned long pushed = 0;
                    int bad = 0;
                    while (pushed < (unsigned long)m1) {
                        ssize_t m2 = splice(pipe_rd, NULL, c->outfd, &doff,
                                            (size_t)m1 - pushed, 0);
                        if (m2 > 0) { pushed += (unsigned long)m2; continue; }
                        if (m2 < 0 && errno == EINTR) continue;
                        bad = 1; break;
                    }
                    if (!bad) {
                        done += (unsigned long)m1;
                        continue;
                    }
                    /* Residue in private pipe == bytes already out of
                     * the source: recover them into staging (F1 fix,
                     * retained for this backup rung), then read tail. */
                    /* Pipe input: residue in the private pipe was
                     * spliced OUT of the source and CANNOT be
                     * re-read -- recover it into staging (never
                     * drain-discard on this path; that is file-only
                     * hygiene). pushed bytes already landed at doff;
                     * residue is m1-pushed. */
                    {
                        unsigned long recovered = 0;
                        unsigned long residue = (unsigned long)m1 - pushed;
                        while (recovered < residue) {
                            ssize_t rn = read(pipe_rd, staging + recovered,
                                              (size_t)(residue - recovered));
                            if (rn > 0) { recovered += (unsigned long)rn; continue; }
                            if (rn < 0 && errno == EINTR) continue;
                            return -1;   /* cannot recover consumed bytes: fail closed */
                        }
                        long tail2 = fr_dist_read_claim(c, staging + recovered,
                                                        want - done - pushed - recovered);
                        if (tail2 < 0)
                            return tail2 == FR_DIST_READ_CANCELLED ? tail2 : -1;
                        *copied_out = done + pushed;
                        if (done + pushed > 0) { __atomic_fetch_add(&c->zc_pipe_chunks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_pipe_data_bytes, done + pushed, __ATOMIC_ACQ_REL); }
                        __atomic_fetch_add(&c->zc_fallbacks, 1, __ATOMIC_ACQ_REL);
                        __atomic_fetch_add(&c->zc_fallback_bytes, recovered + (unsigned long)tail2, __ATOMIC_ACQ_REL);
                        return (long)(done + pushed + recovered + (unsigned long)tail2);
                    }
                }
                if (m1 == 0) break;   /* EOF: all writers closed, pipe drained
                                       * (direct path breaks the same way). Without
                                       * this the final short chunk falls into the
                                       * read tail and counts a spurious fallback. */
                /* Double-splice was PRIMARY above (direct_refused preset);
                 * it only ever served as the refusal backup before, so
                 * its transient errors were never retried in-loop. Now
                 * they must be: NONBLOCK leg-1 can EAGAIN/EINTR after the
                 * readiness poll, and ENOSPC needs the fallow sleep. */
                if (m1 < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                    continue;
                if (m1 < 0 && (errno == ENOSPC || errno == ENOMEM)) {
                    if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
                    struct timespec ts = {0, 10000000};
                    nanosleep(&ts, NULL);
                    continue;
                }
                if (m1 < 0 && (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP)) {
                    /* Leg-1 refused (fd pair rejects pipe->pipe splice):
                     * direct single-splice is the fallback rung. One
                     * slice; on refusal fall through to the read tail. */
                    ssize_t dn = splice(c->infd, NULL, c->outfd, &doff, slice, 0);
                    if (dn > 0) { done += (unsigned long)dn; continue; }
                    if (dn == 0) break;   /* EOF */
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                    if (errno == ENOSPC || errno == ENOMEM) {
                        if (fr_dist_transfer_cancelled(c)) return FR_DIST_READ_CANCELLED;
                        struct timespec ts = {0, 10000000};
                        nanosleep(&ts, NULL);
                        continue;
                    }
                }
            }
            __atomic_store_n(&c->no_splice, 1, __ATOMIC_RELEASE);
            long tail = fr_dist_read_claim(c, staging, want - done);
            if (tail < 0) return tail == FR_DIST_READ_CANCELLED ? tail : -1;
            *copied_out = done;
            if (done > 0) { __atomic_fetch_add(&c->zc_pipe_chunks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_pipe_data_bytes, done, __ATOMIC_ACQ_REL); }
            __atomic_fetch_add(&c->zc_fallbacks, 1, __ATOMIC_ACQ_REL);
            __atomic_fetch_add(&c->zc_fallback_bytes, (unsigned long)tail, __ATOMIC_ACQ_REL);
            return (long)(done + (unsigned long)tail);
        }
        return -1;
    }
    *copied_out = done;
    if (done > 0) { __atomic_fetch_add(&c->zc_pipe_chunks, 1, __ATOMIC_ACQ_REL); __atomic_fetch_add(&c->zc_pipe_data_bytes, done, __ATOMIC_ACQ_REL); }
    return (long)done;
}

/* H1 read-ahead bound (second gauntlet review): single-flight
 * publication (fr_dist_publish_locked) means capacity backpressure
 * gates only the WALKER; the other executors return from
 * publish_locked immediately and would otherwise claim+materialize
 * unboundedly ahead of next_publish -- with a slow/dead consumer,
 * fallow cannot reclaim unpublished ranges, so a large file would
 * be copied wholesale into the memfd (Shmem growth limited only by
 * source size/producer speed).
 *
 * Bound: before allocating a new claim, wait (cancel-aware, 50ms
 * CLOCK_MONOTONIC slices on cv_publish, broadcast per next_publish
 * advance and at walk exit) while
 *     next_claim - next_publish >= W,
 *     W = global_nodes*(L+2) + 2*executors + 4
 * with L the live production chunk_buffer_limit (floor 4, mirroring
 * fr_dist_capacity_ok). The headroom over the bare gn*L+executors
 * form is load-bearing (post-R5 dry run): healthy steady-state depth
 * is already queued(<=gn*L) + materializing(<=executors) + walker
 * in-flight, and Bash discard cells saturated the bare formula every
 * rep (peak == W, throughput -62%) while pylocked stayed under it.
 * W must sit ABOVE healthy depth so the wait fires only on genuine
 * publication stalls. Read-ahead memory is then <~ W*Q bytes.
 * Deadlock-free: the head claim (index == next_publish) is always
 * already allocated by construction of the walk (the walker only
 * advances over claim_done heads), and the walker itself never
 * waits here -- it already holds its claim. Terminal states
 * (cancelled/failed/abort/eof_seen/limit) escape promptly; the
 * 50ms slice bounds observation of cross-process aborts that
 * cannot broadcast this process-private condvar.
 * Returns 1 = proceed to allocate, 0 = stop (terminal). */
/* Single authoritative computation of the effective H1 admission window:
 *     W = global_nodes*(L+2) + 2*executors + 4, capped by claim_window.
 * Used by the admission decision itself and by the admission diagnostic
 * report so the reported window cannot drift from the enforced one. */
static inline uint64_t fr_dist_admission_window(const struct fr_dist_ctx *c, uint32_t *L_out) {
    uint32_t L = __atomic_load_n(&state[0].chunk_buffer_limit, __ATOMIC_RELAXED);
    if (L < 4) L = 4;
    uint64_t W = (uint64_t)(c->global_num_nodes > 0 ? c->global_num_nodes : 1) * (L + 2)
               + 2ull * (uint64_t)(c->num_nodes > 0 ? c->num_nodes : 1) + 4;
    /* Window-full is backpressure, never failure: the effective threshold
     * is min(H1 bound, claim window). With the default 4096 window the H1
     * bound dominates; under the test seam (tiny W) the window wait parks
     * here on cv_publish with the same terminal-state escapes. */
    if (c->claim_window && W > c->claim_window) W = c->claim_window;
    if (L_out) *L_out = L;
    return W;
}

/* Phase A runtime switch: FORKRUN_DPL_ADMISSION_STATS (unset/""/0/off/false/no
 * = disabled). Resolved once per run in main, never read on admission path. */
static int fr_dist_adm_stats_enabled(void) {
    const char *p = get_string_value("FORKRUN_DPL_ADMISSION_STATS");
    if (!p || !p[0]) p = getenv("FORKRUN_DPL_ADMISSION_STATS");
    if (!p || !p[0]) return 0;
    if (!strcmp(p, "0") || !strcmp(p, "false") || !strcmp(p, "off") || !strcmp(p, "no"))
        return 0;
    return 1;
}

static int fr_dist_wait_window(struct fr_dist_ctx *c, struct fr_dist_node_stat *st) {
    int adm = c->adm_stats;
    unsigned long adm_lock_start_ns = 0;
    unsigned long adm_locked_at_ns = 0;
    unsigned long adm_waits_this = 0;
    unsigned long adm_full_this = 0;
    unsigned long adm_cv_ns_this = 0;
    unsigned long adm_last_wake_ns = 0;
    if (adm) adm_lock_start_ns = fr_dist_now_ns();
    pthread_mutex_lock(&c->mu);
    if (adm) {
        adm_locked_at_ns = fr_dist_now_ns();
        st->adm_mutex_wait_ns += adm_locked_at_ns - adm_lock_start_ns;
    }
    for (;;) {
        if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            atomic_load_relaxed(&state[0].emergency_abort)) break;
        if (__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED) ||
            fr_dist_limit_reached(c)) break;
        if (__atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST) &&
            __atomic_load_n(&c->eof_claim, __ATOMIC_SEQ_CST) != ~0ul) break;
        uint64_t W = fr_dist_admission_window(c, NULL);
        if (adm) {
            /* Observed window range across predicate evaluations in this run. */
            if (st->adm_window_min == 0 || (unsigned long)W < st->adm_window_min)
                st->adm_window_min = (unsigned long)W;
            if ((unsigned long)W > st->adm_window_max)
                st->adm_window_max = (unsigned long)W;
        }
        uint64_t nc = __atomic_load_n(&c->next_claim, __ATOMIC_SEQ_CST);
        uint64_t np = (uint64_t)c->next_publish;
        if (nc < np || nc - np < W) break;   /* room: proceed */
        struct timespec _ts;
        clock_gettime(CLOCK_MONOTONIC, &_ts);
        unsigned long _adm_wait_enter_ns = 0;
        if (adm) {
            _adm_wait_enter_ns = (unsigned long)_ts.tv_sec * 1000000000ul
                               + (unsigned long)_ts.tv_nsec;
            st->adm_window_full_observations++;
            st->adm_cv_waits++;
            adm_full_this++;
            adm_waits_this++;
        }
        _ts.tv_nsec += 50000000L;
        if (_ts.tv_nsec >= 1000000000L) { _ts.tv_nsec -= 1000000000L; _ts.tv_sec++; }
        int _wrc = pthread_cond_timedwait(&c->cv_publish, &c->mu, &_ts);
        if (adm) {
            unsigned long _adm_wait_ret_ns = fr_dist_now_ns();
            unsigned long _adm_cv_ns = _adm_wait_ret_ns - _adm_wait_enter_ns;
            st->adm_cv_wait_ns += _adm_cv_ns;
            adm_cv_ns_this += _adm_cv_ns;
            if (_wrc == ETIMEDOUT) st->adm_cv_timeouts++;
            else if (_wrc == 0) st->adm_cv_wakeups++;
            else st->adm_cv_errors++;
            adm_last_wake_ns = _adm_wait_ret_ns;
        }
        if (_wrc != 0 && _wrc != ETIMEDOUT) {
            __atomic_store_n(&c->cancelled, 1, __ATOMIC_SEQ_CST);
            break;
        }
    }
    int proceed = !(__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) ||
                    __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
                    atomic_load_relaxed(&state[0].emergency_abort) ||
                    __atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED) ||
                    fr_dist_limit_reached(c) ||
                    (__atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST) &&
                     __atomic_load_n(&c->eof_claim, __ATOMIC_SEQ_CST) != ~0ul));
    if (adm) {
        unsigned long _adm_now_ns = fr_dist_now_ns();
        /* Hold time = lock-acquired..pre-unlock elapsed minus time spent
         * inside pthread_cond_timedwait (which releases the mutex). */
        unsigned long _adm_elapsed_ns = _adm_now_ns - adm_locked_at_ns;
        st->adm_mutex_hold_ns += _adm_elapsed_ns >= adm_cv_ns_this
                               ? _adm_elapsed_ns - adm_cv_ns_this : 0;
        st->adm_attempts++;
        if (adm_full_this > 0) st->adm_window_full_attempts++;
        if (proceed) {
            if (adm_waits_this == 0) {
                st->adm_immediate_proceed++;
            } else {
                st->adm_proceed_after_wait++;
                if (adm_last_wake_ns != 0) {
                    st->adm_wake_to_admit_ns += _adm_now_ns >= adm_last_wake_ns
                                              ? _adm_now_ns - adm_last_wake_ns : 0;
                    st->adm_wake_to_admit_count++;
                }
            }
        } else {
            st->adm_terminal_stop++;
        }
    }
    pthread_mutex_unlock(&c->mu);
    return proceed;
}

static void *fr_dist_executor(void *arg) {
    struct fr_dist_worker *wk = (struct fr_dist_worker *)arg;
    struct fr_dist_ctx *c = wk->c; int node = wk->node; struct fr_dist_node_stat *st = wk->st;
    st->node = node; st->started = 1;

    if (fr_dist_setup_node(c, node, st) != 0) { fr_dist_fail(c); return NULL; }

    unsigned char *staging = malloc(c->Q ? c->Q : FR_DIST_DEFAULT_Q);
    if (!staging) { fr_dist_fail(c); return NULL; }

    /* Zero-copy rung-2 pipe pair (per-executor, reused across chunks;
       1MiB like the ring splice paths).  Creation failure degrades
       to the pread rung inside fr_dist_transfer_chunk (counted). */
    int zc_pipe_rd = -1, zc_pipe_wr = -1;
    /* R5-08.3: pread-only pre-latches both splice rungs off, so the
     * private pipe is never used -- don't allocate it (report then
     * honestly shows zc_pipe_bytes=0 under pread-v1). */
    if (c->zero_copy && !c->pread_only) {
        int pf[2];
        if (pipe2(pf, O_CLOEXEC) == 0) {
            zc_pipe_rd = pf[0]; zc_pipe_wr = pf[1];
            /* Check the sizing call (Hunch 2): a failed F_SETPIPE_SZ
             * silently leaves 64KiB slices. Record the ACTUAL size
             * for the report either way. */
            if (fcntl(zc_pipe_wr, F_SETPIPE_SZ, 1048576) < 0) {
                fprintf(stderr,
                        "forkrun: DPL executor node=%d: F_SETPIPE_SZ(1MiB) "
                        "failed (%s) -- splice slices at default pipe size\n",
                        node, strerror(errno));
            }
            int actual = fcntl(zc_pipe_wr, F_GETPIPE_SZ);
            if (actual > 0) __atomic_store_n(&c->zc_pipe_bytes, actual, __ATOMIC_RELAXED);
        } else {
            fprintf(stderr,
                    "forkrun: DPL executor node=%d: pipe2 failed (%s) -- "
                    "zero-copy splice rung unavailable, pread fallback\n",
                    node, strerror(errno));
        }
    }

    while (!__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) &&
           !atomic_load_relaxed(&state[0].emergency_abort)) {
        /* M0A: can't reserve + read until capacity + EOF checked. No post-EOF read. */

        /* cancel speculative claims once EOF discovered (re-checked again under c->mu). */
        if (__atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST) &&
            __atomic_load_n(&c->eof_claim, __ATOMIC_SEQ_CST) != ~0ul)
            break;

        /* R5-02: -n cutoff reached (scanners done): stop admitting
         * new claims. In-flight claims still commit+publish below
         * the cutoff via the capacity bypass; the join publishes
         * the sentinel. limit_reached is sticky. */
        if (!__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED) &&
            fr_dist_limit_reached(c)) {
            __atomic_store_n(&c->limit_reached, 1, __ATOMIC_RELAXED);
            pthread_mutex_lock(&c->mu);
            pthread_cond_broadcast(&c->cv_input);
            pthread_mutex_unlock(&c->mu);
            break;
        }
        if (__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED)) break;

        /* H1: bound read-ahead BEFORE allocating (see
         * fr_dist_wait_window). Terminal stop breaks cleanly --
         * the join/EOF path owns completion from here. */
        if (!fr_dist_wait_window(c, st)) break;

        /* bounded claim allocation on existing `next_claim`; i < capacity; no wrap; no OOB. */
        unsigned long i = fr_dist_alloc_claim(c);
        /* H1: record peak read-ahead (diagnostic + window test). */
        if (i != FR_DIST_CLAIM_NONE) {
            uint64_t _nc = __atomic_load_n(&c->next_claim, __ATOMIC_RELAXED);
            uint64_t _np = __atomic_load_n(&c->next_publish, __ATOMIC_RELAXED);
            uint64_t _ahead = (_nc > _np) ? (_nc - _np) : 0;
            uint64_t _cur = __atomic_load_n(&c->max_read_ahead, __ATOMIC_RELAXED);
            while (_ahead > _cur &&
                   !__atomic_compare_exchange_n(&c->max_read_ahead, &_cur, _ahead,
                                                true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        }
        (void)fr_dist_crash_at(1);   /* test-only: immediately after FAA */
        if (i == FR_DIST_CLAIM_NONE) { fr_dist_fail(c); break; }   /* not holding c->mu */

        /* known total: don't claim past EOF. i*Q checked; no overflow. */
        unsigned long raw_off = 0;
        /* G2: absolute offset = origin + (i-base)*Q (fresh: base=origin=0 → i*Q). */
        if (!fr_dist_claim_off_ok(i - c->claim_base, c->Q, &raw_off) ||
            raw_off > ULONG_MAX - c->claim_origin) { fr_dist_fail(c); break; }
        raw_off += c->claim_origin;
        (void)fr_dist_crash_at(2);   /* test-only: before input-turn wait */
        if (c->total_known != ~0ul) {
            if (raw_off >= c->total_known) break;   /* known EOF: not a failure; no read */
            /* `i*Q>=total` can't be reached while raw_off<total; keep explicit. */
        }

        /* want is a pure function of immutable ctx fields + raw_off:
           computed once here for both acquisition paths. */
        unsigned long want = c->Q;
        if (c->total_known != ~0ul) {
            unsigned long room = c->total_known - raw_off;
            if (room < want) want = room;
        }
        int zc_active = c->zero_copy && c->src_is_regular;
        long got = 0;
        unsigned long copied = 0;
        unsigned long t0 = 0;
        if (zc_active) {
            /* Zero-copy path: explicit offsets need no input_turn --
             * executors transfer fully in parallel; only the
             * descriptor commit below is serialized (under c->mu). */
            if (!c->claim_window && i >= c->capacity) break;   /* window: mirror gate in alloc */
            if (!fr_dist_want_ok(raw_off, want, c->Q)) { fr_dist_fail(c); break; }
            if (!fr_dist_raw_end_ok(raw_off, want)) { fr_dist_fail(c); break; }
            t0 = fr_dist_now_ns();
            got = fr_dist_transfer_chunk(c, staging, raw_off, want,
                                         zc_pipe_rd, zc_pipe_wr, &copied);
            (void)fr_dist_crash_at(3);   /* test-only: transfer returned, before descriptor commit */
            pthread_mutex_lock(&c->mu);
        } else {
        /* ---- ordered input acquisition ---- */
        /* M0B: `c->mu` is NOT held across a potentially blocking input read; `fr_dist_wake_all`
           can then acquire it and wake; private cancellation wake pipe interrupts `poll`. */
        pthread_mutex_lock(&c->mu);
        /* recheck EOF + terminal + cancellation UNDER c->mu BEFORE reading; no post-EOF read. */
        while (c->input_turn != i &&
               !__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) && !__atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) &&
               !__atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST) &&
               !__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED) &&
               !atomic_load_relaxed(&state[0].emergency_abort)) {
            /* Parity-1: a private CV cannot be woken cross-process (parent
               ring_abort sets shared emergency_abort but cannot broadcast
               this process-private condvar; no supervisor thread added).
               Bounded timed slices (50 ms) re-evaluate the condition so an
               external abort is observed within one slice. Normal turn
               handoff is still immediate via cv_input broadcasts; internal
               cancellation still wakes instantly via fr_dist_wake_all. */
            struct timespec _ts;
            clock_gettime(CLOCK_MONOTONIC, &_ts);   /* R5-17.5: matches cv_input attr */
            _ts.tv_nsec += 50000000L;              /* +50 ms */
            if (_ts.tv_nsec >= 1000000000L) { _ts.tv_nsec -= 1000000000L; _ts.tv_sec++; }
            int _wrc = pthread_cond_timedwait(&c->cv_input, &c->mu, &_ts);
            if (_wrc == ETIMEDOUT) {
                /* R5-02: cutoff may have landed while parked. */
                if (!__atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED) &&
                    fr_dist_limit_reached(c)) {
                    __atomic_store_n(&c->limit_reached, 1, __ATOMIC_RELAXED);
                    pthread_cond_broadcast(&c->cv_input);
                }
                continue;       /* slice expired: re-evaluate */
            }
            if (_wrc != 0) { __atomic_store_n(&c->cancelled, 1, __ATOMIC_SEQ_CST); break; }
        }
        /* after waiting + before any read: re-establish read permission. */
        if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) || __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&c->limit_reached, __ATOMIC_RELAXED) ||
            atomic_load_relaxed(&state[0].emergency_abort) ||
            c->input_turn != i ||
            (__atomic_load_n(&c->eof_claim, __ATOMIC_SEQ_CST) != ~0ul &&
             i >= __atomic_load_n(&c->eof_claim, __ATOMIC_SEQ_CST))) {
            pthread_mutex_unlock(&c->mu); break;
        }
        if (!c->claim_window && i >= c->capacity) { pthread_mutex_unlock(&c->mu); break; }   /* alloc checked */

        if (!fr_dist_want_ok(raw_off, want, c->Q)) { pthread_mutex_unlock(&c->mu); fr_dist_fail(c); break; }
        if (!fr_dist_raw_end_ok(raw_off, want)) { pthread_mutex_unlock(&c->mu); fr_dist_fail(c); break; }

        /* NOT holding c->mu across read. Single serialized reader (input_turn). */
        pthread_mutex_unlock(&c->mu);

        t0 = fr_dist_now_ns();
        if (c->zero_copy && !c->src_is_regular)
            got = fr_dist_transfer_pipe_chunk(c, staging, raw_off, want,
                                              zc_pipe_rd, zc_pipe_wr, &copied);
        else
            got = fr_dist_read_claim(c, staging, want);   /* interruptible; no timeout; no `mu`. */
        (void)fr_dist_crash_at(3);   /* test-only: read returned, before descriptor commit */

        pthread_mutex_lock(&c->mu);
        }   /* end non-zero-copy acquisition; c->mu held by both paths below */
        if (got == FR_DIST_READ_CANCELLED) {            /* cancelled/failed/abort; no publish; not failing under mu */
            pthread_mutex_unlock(&c->mu); break;
        }
        if (got < 0) {                                  /* input error / broken pipe */
            st->write_failures++; __atomic_fetch_add(&c->total_write_failures, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&c->mu); fr_dist_fail(c); break;   /* not holding c->mu when failing */
        }
        /* recheck after read before committing consumed bytes.
           (Zero-copy path never waits on input_turn -- transfers are
           offset-explicit and parallel -- so the turn check applies
           only to the serialized reader.) */
        if (__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) || __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST) ||
            atomic_load_relaxed(&state[0].emergency_abort) ||
            (!zc_active && c->input_turn != i)) {
            pthread_mutex_unlock(&c->mu); break;
        }
        /* R5-02: cutoff landed while this claim was in flight. A
         * claim at/past the cutoff major must not commit (its bytes
         * lie beyond the -n window); sub-cutoff claims commit and
         * publish via the capacity bypass. Serialized path already
         * consumed the bytes from a pipe -- discarding here loses
         * them, which is exactly the -n contract (stop at limit). */
        if (!zc_active && fr_dist_limit_reached(c)) {
            uint64_t co = atomic_load_acquire(&g_state->limit_cutoff_major);
            if (co > 0 && (uint64_t)i >= co) {
                __atomic_store_n(&c->limit_reached, 1, __ATOMIC_RELAXED);
                c->input_turn++;
                pthread_cond_broadcast(&c->cv_input);
                pthread_mutex_unlock(&c->mu); break;
            }
        }
        unsigned long len = (unsigned long)got;

        /* `raw_off + len` representable; no partial-read misclassification; only n==0 EOF inside read. */
        if (!fr_dist_raw_end_ok(raw_off, len)) { pthread_mutex_unlock(&c->mu); fr_dist_fail(c); break; }

        /* rigorous EOF; partial final claim; no zero-byte slots; cancel in-flight; `total_claims` once. */
        if (len == 0 && c->total_known != ~0ul && raw_off < c->total_known) {
            /* Zero bytes read well before known EOF (review-4
             * shrinkage): committing EOF here would strand later
             * claims past a hole. Fail closed instead. */
            pthread_mutex_unlock(&c->mu); fr_dist_fail(c); break;
        }
        if (len == 0) {                             /* empty EOF observation: NOT a data claim */
            if (!__atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST)) {
                __atomic_store_n(&c->eof_seen, 1, __ATOMIC_SEQ_CST);
                __atomic_store_n(&c->eof_claim, i, __ATOMIC_SEQ_CST);
                { unsigned long tc = __atomic_load_n(&c->total_claims, __ATOMIC_RELAXED);
                  if (i > tc) __atomic_store_n(&c->total_claims, i, __ATOMIC_SEQ_CST); } /* frontier: never regress (parallel commits) */
            }
            c->input_turn++;                        /* ordered; don't strand later waiters */
            pthread_cond_broadcast(&c->cv_input);
            pthread_mutex_unlock(&c->mu);
            /* wake ordered publisher to finish */
            pthread_mutex_lock(&c->mu); pthread_cond_broadcast(&c->cv_publish); pthread_cond_broadcast(&c->cv_done); pthread_mutex_unlock(&c->mu);
            break;
        }
        if (len < want) {                           /* final partial after ACTUAL EOF (not a short read) */
            /* Short mid-stream invariant (single-file review): a
             * short claim whose end is NOT the known total means the
             * source shrank under us (or a rung mis-served) -- later
             * claims would commit past a hole in offset space.
             * Fail closed. Regular files only (unknown-size sources
             * have no total to compare against). */
            if (c->total_known != ~0ul && raw_off + len < c->total_known) {
                pthread_mutex_unlock(&c->mu); fr_dist_fail(c); break;
            }
            if (!__atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST)) {
                __atomic_store_n(&c->eof_seen, 1, __ATOMIC_SEQ_CST);
                __atomic_store_n(&c->eof_claim, i + 1, __ATOMIC_SEQ_CST);
            }
        }
        unsigned long t1 = fr_dist_now_ns();

        /* `total_claims` = count of nonempty byte-bearing claims; under
           c->mu.  Monotonic-max form: identical under turn order, and
           correct when zero-copy executors commit out of order. */
        { unsigned long tc = __atomic_load_n(&c->total_claims, __ATOMIC_RELAXED);
          if (i + 1 > tc) __atomic_store_n(&c->total_claims, i + 1, __ATOMIC_SEQ_CST); }

        /* associate bytes with claim; RELEASE input order BEFORE pwrite */
        /* Slot via fr_dist_slot (window mode: i % claim_window, gated by
         * next_publish_mirror so the previous occupant is published and
         * never read again; sized mode: absolute, i < capacity checked). */
        c->claim_off[fr_dist_slot(c, i)] = raw_off; c->claim_len[fr_dist_slot(c, i)] = len;
        /* M1: target_node == actual writer logical node == executor policy node. NOT `i % num_nodes`. */
        int target = node;
        c->claim_node[fr_dist_slot(c, i)] = target;
        c->input_turn++;
        pthread_cond_broadcast(&c->cv_input);
        pthread_mutex_unlock(&c->mu);

        st->claims_acquired++; st->bytes_acquired += len; st->input_ns += (t1 - t0);
        __atomic_fetch_add(&c->total_acquired, len, __ATOMIC_SEQ_CST);
        /* `total_claims` already set to i+1 under c->mu; no unconditional fetch_add. */

        (void)fr_dist_crash_at(4);   /* test-only: descriptor committed, before pwrite */
        /* ---- materialization: pwrite_lazy remainder ----
           Zero-copy executors already placed `copied` bytes in the
           memfd during transfer; only the pread tail (if any) still
           needs pwriting here, at raw_off+copied from staging[0]. */
        unsigned long t2 = fr_dist_now_ns();
        if (copied < len) {
#ifdef FR_DIST_TEST_CRASHPOINTS
            if (copied == 0 && fr_dist_crash_at(5) && len >= 2) {   /* test-only: genuine partial pwrite */
                (void)!pwrite(c->outfd, staging, len / 2, (off_t)raw_off);
                (void)fr_dist_crash_at(55);
            }
#endif
            if (fr_dist_pwrite_full_ctx(c, c->outfd, staging, len - copied,
                                    raw_off + copied) != 0) {
                st->write_failures++; __atomic_fetch_add(&c->total_write_failures, 1, __ATOMIC_RELAXED);
                fr_dist_fail(c); break;             /* no incomplete publish; wake all; not holding c->mu */
            }
        }
        unsigned long t3 = fr_dist_now_ns();
        st->bytes_materialized += len; st->materialize_ns += (t3 - t2);
        __atomic_fetch_add(&c->total_materialized, len, __ATOMIC_SEQ_CST);

        /* no hole-punch here; production ring_fallow reclaims after consume+reclaim */
        (void)fr_dist_crash_at(6);   /* test-only: pwrite complete, before claim_done */

        /* mark done + ordered publication (no premature publication) */
        pthread_mutex_lock(&c->mu);
        c->claim_done[fr_dist_slot(c, i)] = 1;
        (void)fr_dist_crash_at(7);   /* test-only: claim_done set, before publish */
        fr_dist_publish_locked(c, c->num_nodes);
        pthread_mutex_unlock(&c->mu);
    }

    free(staging);
    if (zc_pipe_rd >= 0) close(zc_pipe_rd);
    if (zc_pipe_wr >= 0) close(zc_pipe_wr);
    pthread_mutex_lock(&c->mu);
    pthread_cond_broadcast(&c->cv_input); pthread_cond_broadcast(&c->cv_publish); pthread_cond_broadcast(&c->cv_done);
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

/* instrumentation + honest reporting (diagnostic; not hot-path placement proof) */
/* Report path transport: Bash shell var first (get_string_value), env
   fallback second -- the Python substrate's get_string_value stub
   returns NULL unconditionally, which silently disabled the report
   for every in-process/Python DPL run until Track 3. */
static const char *fr_dist_report_path(void) {
    const char *p = get_string_value("FORKRUN_NUMA_INGEST_REPORT");
    return p ? p : getenv("FORKRUN_NUMA_INGEST_REPORT");
}
static void fr_dist_report(struct fr_dist_ctx *c, const char *out_env) {
    /* `move_pages`/NUMA-map placement is provided outside hot path where platform permits;
       requested vs established policy vs OBSERVED physical page placement are distinct;
       get_mempolicy readback != physical locality; fake-NUMA != physical. */
    if (!out_env) return;
    FILE *f = fopen(out_env, "w"); if (!f) return;
    /* Actual rung accounting: a rung can refuse (EXDEV cross-mount
       CFR) and serve every chunk below its level -- say so. */
    unsigned long zc_cfr_n = __atomic_load_n(&c->zc_cfr_chunks, __ATOMIC_RELAXED);
    unsigned long zc_spl_n = __atomic_load_n(&c->zc_splice_chunks, __ATOMIC_RELAXED);
    unsigned long zc_pipe_n = __atomic_load_n(&c->zc_pipe_chunks, __ATOMIC_RELAXED);
    /* R5-17.7: classification must account for fallback-served bytes on
     * the FILE ladder too. A chunk credited to CFR/splice that also
     * fell back for its tail (mixed chunk) made the transfer read as
     * pure "copy_file_range"/"splice" while zc_fallbacks said otherwise
     * -- rental conclusions drawn from the transfer field alone were
     * wrong. Mirror the pipe branch: append "+read(mixed)" whenever
     * fallbacks served any bytes. Tests that tally these strings treat
     * each distinct value as its own bucket, which is the point. */
    char xfer_buf[64];
    unsigned long zc_fb_n = __atomic_load_n(&c->zc_fallbacks, __ATOMIC_RELAXED);
    const char *xfer_base = "read_pwrite";
    if (c->zero_copy && c->src_is_regular)
        xfer_base = (zc_cfr_n && !zc_spl_n) ? "copy_file_range"
                  : (zc_spl_n && !zc_cfr_n) ? "splice"
                  : (zc_cfr_n || zc_spl_n) ? "mixed" : "read_pwrite";
    else if (c->zero_copy && zc_pipe_n > 0)
        xfer_base = "splice";
    if ((c->zero_copy && (zc_cfr_n || zc_spl_n || zc_pipe_n)) && zc_fb_n > 0 && strcmp(xfer_base, "read_pwrite") != 0)
        snprintf(xfer_buf, sizeof(xfer_buf), "%s+read(mixed)", xfer_base);
    else
        snprintf(xfer_buf, sizeof(xfer_buf), "%s", xfer_base);
    const char *xfer = xfer_buf;
    /* Compute attempts/successes BEFORE the single header write
     * (external review R2 nit: previously rewound and rewrote).
     * Name is honest: attempts include the EPERM-degraded case
     * where the policy was NOT established (R1-F6). */
    unsigned long sp_calls = 0, sp_ok = 0;
    int placement_degraded = 0;
    for (int i = 0; i < c->num_nodes; i++) {
        sp_calls += (unsigned long)c->stats[i].set_mempolicy_calls;
        if (c->stats[i].mempolicy_ok) sp_ok++;
        else if (c->stats[i].started && !c->numa_blind) placement_degraded = 1;
    }
    fprintf(f, "{\"mode\":\"%s\",\"executor_count\":%d,\"num_nodes\":%d,\"Q\":%lu,"
               "\"total_claims\":%lu,\"total_acquired\":%lu,\"total_materialized\":%lu,"
               "\"total_write_failures\":%lu,\"cancelled\":%d,\"failed\":%d,"
               "\"set_mempolicy_attempts_total\":%lu,\"set_mempolicy_success_total\":%lu,\"one_shared_memfd\":true,"
               "\"no_mbind\":true,\"no_per_claim_policy\":true,\"pwrite_lazy\":true,"
               "\"ordered_input_acquisition\":%s,\"ordered_publication\":true,"
               "\"numa_blind\":%s,\"placement_mode\":\"%s\",\"attach_mode\":%d,\"claim_base\":%lu,\"claim_origin\":%lu,"
               "\"zero_copy\":%s,\"pread_only\":%s,\"placement_degraded\":%s,\"transfer\":\"%s\",\"zc_fallbacks\":%lu,\"zc_pipe_bytes\":%d,\"zc_pipe_chunks\":%lu,\"zc_cfr_chunks\":%lu,\"zc_splice_chunks\":%lu,\"zc_cfr_bytes\":%lu,\"zc_splice_bytes\":%lu,\"zc_pipe_data_bytes\":%lu,\"zc_fallback_bytes\":%lu,\"max_read_ahead_claims\":%lu,\"nodes\":[",
               FR_DIST_MODE_NAME, c->num_nodes, c->num_nodes, c->Q,
               c->total_claims, c->total_acquired, c->total_materialized,
               c->total_write_failures, __atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST), __atomic_load_n(&c->failed, __ATOMIC_SEQ_CST), sp_calls, sp_ok,
               (c->zero_copy && c->src_is_regular) ? "false" : "true",
               c->numa_blind ? "true" : "false",
               c->numa_blind ? "numa-blind" : "numa-aware",
               c->attach_mode, c->claim_base, c->claim_origin,
               c->zero_copy ? "true" : "false",
               c->pread_only ? "true" : "false",
               placement_degraded ? "true" : "false",
               xfer,
               __atomic_load_n(&c->zc_fallbacks, __ATOMIC_RELAXED), c->zc_pipe_bytes,
               zc_pipe_n, zc_cfr_n, zc_spl_n,
               __atomic_load_n(&c->zc_cfr_bytes, __ATOMIC_RELAXED),
               __atomic_load_n(&c->zc_splice_bytes, __ATOMIC_RELAXED),
               __atomic_load_n(&c->zc_pipe_data_bytes, __ATOMIC_RELAXED),
               __atomic_load_n(&c->zc_fallback_bytes, __ATOMIC_RELAXED),
               __atomic_load_n(&c->max_read_ahead, __ATOMIC_RELAXED));
    for (int i = 0; i < c->num_nodes; i++) {
        struct fr_dist_node_stat *s = &c->stats[i];
        fprintf(f, "%s{\"node\":%d,\"started\":%d,\"affinity_ok\":%d,\"mempolicy_ok\":%d,"
                   "\"set_mempolicy_calls\":%d,\"claims_acquired\":%lu,\"bytes_acquired\":%lu,"
                   "\"bytes_materialized\":%lu,\"write_failures\":%lu,\"input_ns\":%lu,"
                   "\"materialize_ns\":%lu}",
                   i ? "," : "", s->node, s->started, s->affinity_ok, s->mempolicy_ok,
                   s->set_mempolicy_calls, s->claims_acquired, s->bytes_acquired,
                   s->bytes_materialized, s->write_failures, s->input_ns, s->materialize_ns);
    }
    if (c->adm_stats) {
        uint32_t adm_L = 0;
        uint64_t adm_W = fr_dist_admission_window(c, &adm_L);
        struct fr_dist_adm_totals agg;
        memset(&agg, 0, sizeof(agg));
        for (int i = 0; i < c->num_nodes; i++) {
            struct fr_dist_node_stat *s = &c->stats[i];
            agg.attempts += s->adm_attempts;
            agg.immediate_proceed += s->adm_immediate_proceed;
            agg.proceed_after_wait += s->adm_proceed_after_wait;
            agg.terminal_stop += s->adm_terminal_stop;
            agg.window_full_attempts += s->adm_window_full_attempts;
            agg.window_full_observations += s->adm_window_full_observations;
            agg.cv_waits += s->adm_cv_waits;
            agg.cv_timeouts += s->adm_cv_timeouts;
            agg.cv_wakeups += s->adm_cv_wakeups;
            agg.cv_errors += s->adm_cv_errors;
            agg.mutex_wait_ns += s->adm_mutex_wait_ns;
            agg.mutex_hold_ns += s->adm_mutex_hold_ns;
            agg.cv_wait_ns += s->adm_cv_wait_ns;
            agg.wake_to_admit_count += s->adm_wake_to_admit_count;
            agg.wake_to_admit_ns += s->adm_wake_to_admit_ns;
            if (s->adm_window_min &&
                (agg.window_min == 0 || s->adm_window_min < agg.window_min))
                agg.window_min = s->adm_window_min;
            if (s->adm_window_max > agg.window_max)
                agg.window_max = s->adm_window_max;
        }
        fprintf(f, "],\"admission_window_stats\":{\"schema\":\"dpl_admission_window_stats_v1\","
                   "\"executor_count\":%d,\"shard_count\":%d,"
                   "\"effective_admission_window_size\":%lu,\"claim_window\":%lu,"
                   "\"chunk_buffer_limit_effective\":%u,\"totals\":{"
                   "\"attempts\":%lu,\"immediate_proceed\":%lu,\"proceed_after_wait\":%lu,"
                   "\"terminal_stop\":%lu,\"window_full_attempts\":%lu,"
                   "\"window_full_observations\":%lu,\"cv_waits\":%lu,\"cv_timeouts\":%lu,"
                   "\"cv_wakeups\":%lu,\"cv_errors\":%lu,\"mutex_wait_ns\":%lu,"
                   "\"mutex_hold_ns\":%lu,\"cv_wait_ns\":%lu,"
                   "\"wake_to_admit_count\":%lu,\"wake_to_admit_ns\":%lu,"
                   "\"window_size_min\":%lu,\"window_size_max\":%lu},\"per_executor\":[",
                c->num_nodes, c->global_num_nodes,
                (unsigned long)adm_W, c->claim_window, (unsigned)adm_L,
                agg.attempts, agg.immediate_proceed, agg.proceed_after_wait,
                agg.terminal_stop, agg.window_full_attempts,
                agg.window_full_observations, agg.cv_waits, agg.cv_timeouts,
                agg.cv_wakeups, agg.cv_errors, agg.mutex_wait_ns,
                agg.mutex_hold_ns, agg.cv_wait_ns, agg.wake_to_admit_count,
                agg.wake_to_admit_ns, agg.window_min, agg.window_max);
        for (int i = 0; i < c->num_nodes; i++) {
            struct fr_dist_node_stat *s = &c->stats[i];
            fprintf(f, "%s{\"index\":%d,\"node\":%d,\"started\":%d,"
                       "\"attempts\":%lu,\"immediate_proceed\":%lu,"
                       "\"proceed_after_wait\":%lu,\"terminal_stop\":%lu,"
                       "\"window_full_attempts\":%lu,\"window_full_observations\":%lu,"
                       "\"cv_waits\":%lu,\"cv_timeouts\":%lu,\"cv_wakeups\":%lu,"
                       "\"cv_errors\":%lu,\"mutex_wait_ns\":%lu,\"mutex_hold_ns\":%lu,"
                       "\"cv_wait_ns\":%lu,\"wake_to_admit_count\":%lu,"
                       "\"wake_to_admit_ns\":%lu,\"window_size_min\":%lu,"
                       "\"window_size_max\":%lu}",
                       i ? "," : "", i, s->node, s->started,
                       s->adm_attempts, s->adm_immediate_proceed,
                       s->adm_proceed_after_wait, s->adm_terminal_stop,
                       s->adm_window_full_attempts, s->adm_window_full_observations,
                       s->adm_cv_waits, s->adm_cv_timeouts, s->adm_cv_wakeups,
                       s->adm_cv_errors, s->adm_mutex_wait_ns, s->adm_mutex_hold_ns,
                       s->adm_cv_wait_ns, s->adm_wake_to_admit_count,
                       s->adm_wake_to_admit_ns, s->adm_window_min, s->adm_window_max);
        }
        fprintf(f, "]}");
    }
    if (c->adm_stats) {
        fprintf(f, ",\"placement_note\":\"requested!=established!=observed; move_pages diagnostic "
                   "outside hot path; fake-NUMA not physical locality\"}\n");
    } else {
        fprintf(f, "],\"placement_note\":\"requested!=established!=observed; move_pages diagnostic "
                   "outside hot path; fake-NUMA not physical locality\"}\n");
    }
    fclose(f);
}

/* G2 attach identity: dev:ino:size:mtim_s:mtim_ns:ctim_s:ctim_ns:origin,
   all decimal u64 (origin must be 0 — fresh DPL always starts at offset 0). */
static int fr_dist_parse_identity(const char *s, uint64_t out[8]) {
    if (!s || !s[0]) return -1;
    char tmp[256]; snprintf(tmp, sizeof(tmp), "%s", s);
    char *save = NULL; int k = 0;
    for (char *t = strtok_r(tmp, ":", &save); t; t = strtok_r(NULL, ":", &save)) {
        if (k >= 8 || t[0] == '-') return -1;
        char *e = NULL; errno = 0;
        unsigned long long v = strtoull(t, &e, 10);
        if (errno == ERANGE || e == t || *e != '\0') return -1;
        out[k++] = (uint64_t)v;
    }
    return k == 8 ? 0 : -1;
}

static int ring_numa_ingest_distributed_pwrite_lazy_main(int argc, char **argv) {
    /* args: infd outfd num_nodes [ordered] [mode] [nodes-csv] [claim-quantum]
       G2 attach: + [attach-v1] [identity-csv] */
    if (argc < 4) return EXECUTION_FAILURE;
    int infd = atoi(argv[1]); int outfd = atoi(argv[2]); int num_nodes = atoi(argv[3]);
    if (infd < 0 || outfd < 0) return EXECUTION_FAILURE;
    /* Track 3: trailing option tokens from argv[7] on.  Recognized:
       "attach-v1" (next token = identity csv) and "numa-blind-v1".
       Order-independent; unknown token fails closed, exactly as an
       unrecognized argv[7] did before blind existed.  A blind attach
       MUST repeat the token (restart preserves placement mode
       explicitly; gen1 attestation still governs validation). */
    int attach_mode = 0;
    int numa_blind = 0;
    int zero_copy = 0;
    int pread_only = 0;
    const char *attach_identity = NULL;
    for (int ai = 7; ai < argc; ai++) {
        if (!argv[ai] || !argv[ai][0]) continue;
        if (strcmp(argv[ai], "attach-v1") == 0) {
            if (attach_mode || ai + 1 >= argc || !argv[ai + 1] || !argv[ai + 1][0])
                return EXECUTION_FAILURE;
            attach_mode = 1;
            attach_identity = argv[++ai];
        } else if (strcmp(argv[ai], "numa-blind-v1") == 0) {
            numa_blind = 1;
        } else if (strcmp(argv[ai], "zero-copy-v1") == 0) {
            zero_copy = 1;
        } else if (strcmp(argv[ai], "pread-v1") == 0) {
            zero_copy = 1;      /* parallel explicit-offset path */
            pread_only = 1;     /* rungs pre-latched below */
        } else {
            return EXECUTION_FAILURE;
        }
    }

    /* explicit opt-in only */
    const char *mode = (argc >= 5 && argv[4] && argv[4][0]) ? argv[4] : get_string_value("FORKRUN_NUMA_INGEST");
    if (!mode || strcmp(mode, FR_DIST_MODE_NAME) != 0) return EXECUTION_FAILURE;

    /* R5-05: the argv blind token must agree with the engine global
     * armed at ring_init. Mismatch = half-blind run (executors
     * unpinned, everyone else pinned) attested as blind -- fail
     * closed on fresh AND attach entries. */
    if (numa_blind != (int)g_numa_blind) return EXECUTION_FAILURE;

    /* M1: global logical-node index space = production `global_num_nodes`/`num_nodes` arg; separate from selected count. */
    int global_num_nodes = num_nodes;
    if (global_num_nodes < 1) global_num_nodes = 1;
    if (global_num_nodes > FR_DIST_MAX_NODES) return EXECUTION_FAILURE;
    /* Fresh-run bound mirror (review-4): attach checks this too;
     * state[] indexing must never exceed what ring_init allocated. */
    if (!attach_mode && g_state && allocated_num_nodes > 0 &&
        global_num_nodes > (int)allocated_num_nodes) return EXECUTION_FAILURE;

    /* user-selectable node subset; default available nodes; invalid => clear error, fail safe */
    int nodes[FR_DIST_MAX_NODES]; int n_nodes = 0;
    const char *nodes_csv = (argc >= 6 && argv[5]) ? argv[5] : get_string_value("FORKRUN_NUMA_INGEST_NODES");
    if (nodes_csv && nodes_csv[0]) {
        char tmp[1024]; snprintf(tmp, sizeof(tmp), "%s", nodes_csv); char *save = NULL;
        for (char *t = strtok_r(tmp, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char *end = NULL; long v = strtol(t, &end, 10);
            /* Strict (review-4): trailing garbage ("0abc") fails closed. */
            if (end == t || (end && *end != '\0') || v < 0 || v >= global_num_nodes) return EXECUTION_FAILURE; /* invalid; arbitrary valid subsets; global space */
            /* duplicate check */
            for (int k = 0; k < n_nodes; k++) if (nodes[k] == (int)v) return EXECUTION_FAILURE;
            if (n_nodes >= FR_DIST_MAX_NODES) return EXECUTION_FAILURE;
            nodes[n_nodes++] = (int)v;
        }
    }
    if (n_nodes == 0) {
        int requested = global_num_nodes;   /* all global logical nodes */
        if (requested > FR_DIST_MAX_NODES) requested = FR_DIST_MAX_NODES;
        for (int i = 0; i < requested; i++) nodes[n_nodes++] = i;
    }
    num_nodes = n_nodes;                    /* selected executor count; distinct from global_num_nodes */

    unsigned long Q = FR_DIST_DEFAULT_Q;
    const char *qs = (argc >= 7 && argv[6]) ? argv[6] : get_string_value("FORKRUN_NUMA_INGEST_CLAIM");
    if (qs && qs[0]) {
        char *e = NULL; unsigned long v;
        errno = 0;
        v = strtoul(qs, &e, 0);
        /* M0A: reject unrepresentable Q; no arbitrary performance ceiling.
           `strtoul` wraps negatives + clamps ERANGE to ULONG_MAX; reject. type/syscall-representable only. */
        if (e == qs) return EXECUTION_FAILURE;   /* gauntlet: unparseable Q fails closed -- silently defaulting to 2MiB made Bash/frontend adoption mask a bad request */
        else if (*e != '\0') return EXECUTION_FAILURE;             /* trailing garbage (review-4) */
        else if (errno == ERANGE) return EXECUTION_FAILURE;
        else if (v == ULONG_MAX) return EXECUTION_FAILURE;     /* cannot represent +1; `strtoul("-1")` wrap */
        else if (qs[0] == '-') return EXECUTION_FAILURE;       /* negative */
        else if (v >= 1) Q = v;
    }
    if (Q < 1) Q = 1;
    if (!fr_dist_size_ok(Q)) return EXECUTION_FAILURE;          /* Q!=0; Q<=SIZE_MAX; Q<=INT64_MAX; malloc/staging safe */
    /* R5-15 (corrected by post-R5 dry run): minor-field wrap guard with
     * PRODUCTION PARITY -- ring_numa_ingest_main CLAMPS chunk_size to
     * FR_MINOR_MASK*min_batch_sz (forkrun_ring.c:3151), it does not
     * fail. DPL's original fail-closed choice broke planned rental
     * qsweep cells (Q=4MiB and 16MiB both exceed the bound at
     * min_batch_sz=1): mirror production and clamp. The attested Q is
     * the clamped value, so frontends compare attested-vs-requested
     * with the clamp-boundary rule (attested == requested, or attested
     * is an exact FR_MINOR_MASK multiple below the request). */
    {
        uint64_t min_batch_sz = (state && state[0].mode_byte && state[0].cfg_batch_start > 0)
            ? (uint64_t)state[0].cfg_batch_start : 1;
        uint64_t qbound = FR_MINOR_MASK * min_batch_sz;
        if (qbound > 0 && (uint64_t)Q > qbound) Q = (unsigned long)qbound;
    }
    /* independent of downstream worker batch + Python producer write */

    struct stat st; unsigned long total = ~0ul; int src_is_regular = 0;
    unsigned long src_base = 0;   /* INVARIANTS §16: base is 0, by reset */
    /* Pipe-input parity with legacy ingest (forkrun_ring.c:3133/8492):
     * a default 64KiB pipe throttles producer/consumer handshake on
     * every claim; attempt the 1MiB resize on FIFO sources. Failure is
     * non-fatal (restricted environments may refuse) -- the resize is
     * a throughput optimization, never a correctness gate. (Gauntlet
     * pipe-baseline catch: DPL was the only ingest path not resizing.) */
    if (fstat(infd, &st) == 0 && S_ISFIFO(st.st_mode)) {
        (void)fcntl(infd, F_SETPIPE_SZ, 1048576);
    }
    if (fstat(infd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
        src_is_regular = 1;
        /* §16 enforced by reset, fresh runs: a caller-positioned fd
         * (shell header idiom) is rewound to byte 0 HERE, in the
         * ingest child that owns the coordinate origin -- the same
         * pattern core_scanner_loop uses (explicit SEEK_SET, base
         * hardcoded 0). Attach seeks to att_B itself below and must
         * find the position irrelevant besides that. Unseekable
         * regular files cannot honor the contract: fail closed. */
        if (!attach_mode && lseek(infd, 0, SEEK_SET) < 0)
            return EXECUTION_FAILURE;
        total = (unsigned long)st.st_size - src_base;
    }

    /* G2 attach preflight (all validation before any shared mutation):
       seekable regular file + identity match + no abort in flight +
       G1 frontier reconciliation + byte-frontier derivation. */
    uint64_t att_P = 0, att_B = 0, att_lag = 0;
    int att_sentinel = 0, att_last_target = -1;
    int att_term_node = -1;   /* terminal queue node, for lag-repair wake */
    if (attach_mode) {
        if (!attach_identity) return EXECUTION_FAILURE;
        uint64_t ident[8];
        if (fr_dist_parse_identity(attach_identity, ident) != 0) return EXECUTION_FAILURE;
        if (ident[7] != 0) return EXECUTION_FAILURE;      /* nonzero origin unsupported */
        if (total == ~0ul) return EXECUTION_FAILURE;      /* not a sized regular file */
        if ((uint64_t)st.st_dev != ident[0] || (uint64_t)st.st_ino != ident[1] ||
            (uint64_t)st.st_size != ident[2] ||
            (uint64_t)st.st_mtim.tv_sec != ident[3] || (uint64_t)st.st_mtim.tv_nsec != ident[4] ||
            (uint64_t)st.st_ctim.tv_sec != ident[5] || (uint64_t)st.st_ctim.tv_nsec != ident[6])
            return EXECUTION_FAILURE;                     /* identity mismatch: fail closed */
        if (lseek(infd, 0, SEEK_CUR) < 0) return EXECUTION_FAILURE;  /* seekability probe */
        /* Guard order (R5-03): state pointers first, then the token
         * acquire, THEN any attested field reads. Reading
         * dpl_launch_src_base before the NULL/token checks both
         * dereferenced a possibly-NULL g_state and broke the
         * token-last acquire ordering. */
        if (!g_state || !state || global_num_nodes > (int)allocated_num_nodes)
            return EXECUTION_FAILURE;
        if (__atomic_load_n(&g_state->dpl_launch_token, __ATOMIC_ACQUIRE) != 1)
            return EXECUTION_FAILURE;                     /* no gen-1 attestation to continue */
        /* Inherited-offset continuity (review-4): gen-1 with a
         * nonzero base ingested [base, size) into memfd [0, ...).
         * Attach derives memfd-space frontier B and seeks the SOURCE
         * to B -- correct only when base==0. A nonzero-base launch is
         * therefore attach-ineligible: fail closed here rather than
         * silently splice wrong bytes. (Frontends already gate this:
         * identity origin==0 is required for restart eligibility.) */
        if (__atomic_load_n(&g_state->dpl_launch_src_base, __ATOMIC_ACQUIRE) != 0)
            return EXECUTION_FAILURE;                     /* nonzero-base launch: no attach */
        /* Attestation continuity (single-file review probe 5): the
         * replacement must be the SAME configuration gen-1 attested
         * -- placement mode, Q, selected mask, global nodes, and
         * transfer variant. A frontend passing a flipped blind/ZC
         * token at attach must fail closed here, not silently
         * contaminate the control measurement. */
        {
            uint64_t want_mode = (uint64_t)(numa_blind ? 2 : 1);
            if (__atomic_load_n(&g_state->dpl_launch_mode_code, __ATOMIC_ACQUIRE) != want_mode)
                return EXECUTION_FAILURE;                 /* placement mode flipped */
            if (__atomic_load_n(&g_state->dpl_launch_q, __ATOMIC_ACQUIRE) != (uint64_t)Q)
                return EXECUTION_FAILURE;                 /* Q changed */
            if (__atomic_load_n(&g_state->dpl_launch_global_nodes, __ATOMIC_ACQUIRE) != (uint64_t)global_num_nodes)
                return EXECUTION_FAILURE;                 /* topology changed */
            {
                uint64_t want_zc = pread_only ? 2 : (zero_copy ? 1 : 0);
                if (__atomic_load_n(&g_state->dpl_launch_zero_copy, __ATOMIC_ACQUIRE) != want_zc)
                    return EXECUTION_FAILURE;             /* transfer variant changed (0/1/2 exact) */
            }
            uint64_t want_mask[8] = {0};
            for (int k = 0; k < n_nodes; k++)
                if (nodes[k] >= 0 && nodes[k] < FR_DIST_MAX_NODES)
                    want_mask[nodes[k] / 64] |= (1ull << (nodes[k] % 64));
            for (int w = 0; w < 8; w++)
                if (__atomic_load_n(&g_state->dpl_launch_selected_mask[w], __ATOMIC_ACQUIRE) != want_mask[w])
                    return EXECUTION_FAILURE;             /* selected set changed */
        }
        if (atomic_load_relaxed(&state[0].emergency_abort)) return EXECUTION_FAILURE;
        int N = global_num_nodes;
        uint64_t *heads = (uint64_t *)calloc((size_t)N, sizeof(uint64_t));
        if (!heads) return EXECUTION_FAILURE;
        uint64_t Hpre = 0; int ovf = 0;
        for (int n = 0; n < N; n++) {
            heads[n] = __atomic_load_n(&state[n].chunk_queue_head, __ATOMIC_ACQUIRE);
            if (heads[n] > UINT64_MAX - Hpre) ovf = 1; else Hpre += heads[n];
        }
        uint64_t pub_idx = __atomic_load_n(&g_state->ingest_publish_idx, __ATOMIC_ACQUIRE);
        uint64_t eof_raw = __atomic_load_n(&g_state->ingest_eof_idx, __ATOMIC_ACQUIRE);
        struct fr_dpl_frontier_term term; const struct fr_dpl_frontier_term *term_p = NULL;
        struct fr_dpl_attach_meta dmeta; const struct fr_dpl_attach_meta *dmeta_p = NULL;
        uint64_t H = 0, smj = 0;
        if (!ovf && Hpre > 0) {
            uint64_t M = Hpre - 1; int tnode = -1, matches = 0;
            for (int n = 0; n < N; n++) {
                if (heads[n] == 0) continue;
                if (state[n].chunk_queue[(heads[n] - 1) & META_RING_MASK] == M) { matches++; tnode = n; }
            }
            if (matches == 1) {
                att_term_node = tnode;
                struct ChunkMeta *tm = &g_state->meta_ring[M & META_RING_MASK];
                term.raw_length = tm->raw_length; term.major_id = tm->major_id;
                term.target_node = tm->target_node; term.queue_major = M; term.queue_node = tnode;
                term_p = &term;
            }
        }
        int rc = ovf ? -1 : fr_dpl_frontier_reconcile(N, heads, pub_idx, eof_raw, term_p,
                                                      &H, &att_P, &att_sentinel, &smj, &att_lag);
        if (rc != 0) { free(heads); return EXECUTION_FAILURE; }
        if (att_sentinel) {
            if (att_P > 0) {
                uint64_t dm = att_P - 1;
                struct ChunkMeta *mm = &g_state->meta_ring[dm & META_RING_MASK];
                dmeta.raw_offset = mm->raw_offset; dmeta.raw_length = mm->raw_length;
                dmeta.major_id = mm->major_id; dmeta.target_node = mm->target_node;
                dmeta_p = &dmeta;
            }
        } else if (att_P > 0) {
            struct ChunkMeta *mm = &g_state->meta_ring[(att_P - 1) & META_RING_MASK];
            dmeta.raw_offset = mm->raw_offset; dmeta.raw_length = mm->raw_length;
            dmeta.major_id = mm->major_id; dmeta.target_node = mm->target_node;
            dmeta_p = &dmeta;
        }
        if (fr_dpl_attach_derive(Q, total, att_P, att_sentinel, dmeta_p,
                                 nodes, n_nodes, &att_B, &att_last_target) != 0) {
            free(heads); return EXECUTION_FAILURE;
        }
        free(heads);
    }

    /* M0A: capacity `ceil(total/Q)+4+num_executors` or finite unknown cap; checked overflow + calloc representability. */
    unsigned long capacity;
    if (!fr_dist_capacity_compute(total, Q, num_nodes, &capacity)) return EXECUTION_FAILURE;

    if (attach_mode && (total == ~0ul || att_P >= capacity)) return EXECUTION_FAILURE;
    struct fr_dist_ctx c; memset(&c, 0, sizeof(c));
    c.adm_stats = fr_dist_adm_stats_enabled();
    c.infd = infd; c.outfd = outfd; c.num_nodes = num_nodes; c.global_num_nodes = global_num_nodes; c.Q = Q; c.total_known = total;
    c.eof_claim = ~0ul;
    c.cancelled = 0; c.failed = 0; c.capacity = capacity;
    c.claim_window = (total == ~0ul) ? capacity : 0;
    c.next_publish_mirror = (unsigned long)att_P;
    /* G2: absolute baselines (fresh: P=B=0, identical to historical init). */
    c.next_claim = (unsigned long)att_P; c.input_turn = (unsigned long)att_P;
    c.next_publish = (unsigned long)att_P; c.total_claims = (unsigned long)att_P;
    c.published_count = (unsigned long)att_P;
    c.total_acquired = (unsigned long)att_B; c.total_materialized = (unsigned long)att_B;
    c.published_bytes = (unsigned long)att_B;
    c.last_target = att_last_target;
    c.claim_base = (unsigned long)att_P; c.claim_origin = (unsigned long)att_B;
    c.attach_mode = attach_mode;
    c.wake_r = -1; c.wake_w = -1; c.nodes = nodes;
    c.numa_blind = numa_blind;
    c.zero_copy = zero_copy;
    c.pread_only = pread_only;
    /* Gauntlet: pread-v1 is a regular-file-only variant (parallel
     * explicit-offset pread). On a pipe it cannot pread; accepting it
     * silently became serialized read_claim while the report claimed
     * pread_only=true. Fail closed at entry instead. */
    if (pread_only && !(fstat(infd, &st) == 0 && S_ISREG(st.st_mode))) return EXECUTION_FAILURE;
    if (pread_only) { c.no_copy_range = 1; c.no_splice = 1; }
    c.src_is_regular = src_is_regular;
    c.src_base = src_base;
    c.claim_done = calloc(capacity, sizeof(int));
    c.claim_off = calloc(capacity, sizeof(unsigned long));
    c.claim_len = calloc(capacity, sizeof(unsigned long));
    c.claim_node = calloc(capacity, sizeof(int));
    c.stats = calloc((size_t)num_nodes, sizeof(struct fr_dist_node_stat));
    if (!c.claim_done || !c.claim_off || !c.claim_len || !c.claim_node || !c.stats) {
        free(c.claim_done); free(c.claim_off); free(c.claim_len); free(c.claim_node); free(c.stats);
        return EXECUTION_FAILURE;
    }
    if (pthread_mutex_init(&c.mu, NULL) != 0) { /* sync failure */ return EXECUTION_FAILURE; }
    if (pthread_mutex_init(&c.splice_mu, NULL) != 0) { return EXECUTION_FAILURE; }
    {   /* R5-17.5: CLOCK_MONOTONIC condvars. cv_input timedwaits use
         * 50ms slices that bound external-abort observation; a wall-clock
         * step (NTP, suspend/resume, admin date change) must not be able
         * to stretch or collapse those slices. cv_publish/cv_done take
         * the same attr for one consistent clock discipline. */
        pthread_condattr_t cattr;
        if (pthread_condattr_init(&cattr) != 0) return EXECUTION_FAILURE;
        if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) != 0 ||
            pthread_cond_init(&c.cv_input, &cattr) != 0 ||
            pthread_cond_init(&c.cv_publish, &cattr) != 0 ||
            pthread_cond_init(&c.cv_done, &cattr) != 0) { /* sync failure */ return EXECUTION_FAILURE; }
        pthread_condattr_destroy(&cattr);
    }

    /* M0B private per-run cancellation wake pipe; NOT early-flush; NOT shared; cleaned up at teardown. */
    {
        int wp[2];
        if (pipe(wp) != 0) { /* sync/resource failure */ return EXECUTION_FAILURE; }
        c.wake_r = wp[0]; c.wake_w = wp[1];
        fcntl(c.wake_r, F_SETFL, O_NONBLOCK);
        fcntl(c.wake_w, F_SETFL, O_NONBLOCK);
        fcntl(c.wake_r, F_SETFD, FD_CLOEXEC);
        fcntl(c.wake_w, F_SETFD, FD_CLOEXEC);
    }

    /* G3-closure launch attestation: fresh DPL entries only, after ALL
       argument validation, before any input read or executor spawn. Fields
       first (relaxed), fence, token release LAST. Attach never re-attests
       (gen1 attestation is the contract the parent validates against). */
    if (!attach_mode && g_state) {
        uint64_t mask[8] = {0};
        for (int k = 0; k < n_nodes; k++)
            if (nodes[k] >= 0 && nodes[k] < FR_DIST_MAX_NODES)
                mask[nodes[k] / 64] |= (1ull << (nodes[k] % 64));
        for (int w = 0; w < 8; w++)
            __atomic_store_n(&g_state->dpl_launch_selected_mask[w], mask[w], __ATOMIC_RELAXED);
        __atomic_store_n(&g_state->dpl_launch_infd, (uint64_t)infd, __ATOMIC_RELAXED);
        __atomic_store_n(&g_state->dpl_launch_outfd, (uint64_t)outfd, __ATOMIC_RELAXED);
        __atomic_store_n(&g_state->dpl_launch_global_nodes, (uint64_t)global_num_nodes, __ATOMIC_RELAXED);
        __atomic_store_n(&g_state->dpl_launch_q, (uint64_t)Q, __ATOMIC_RELAXED);
        /* mode_code: 1 = NUMA-aware DPL, 2 = NUMA-blind DPL (Track 3).
           Consumers validate against the mode they requested. */
        __atomic_store_n(&g_state->dpl_launch_mode_code,
                         (uint64_t)(numa_blind ? 2 : 1), __ATOMIC_RELAXED);
        __atomic_store_n(&g_state->dpl_launch_zero_copy,
                         (uint64_t)(pread_only ? 2 : (zero_copy ? 1 : 0)), __ATOMIC_RELAXED);
        __atomic_store_n(&g_state->dpl_launch_src_base,
                         (uint64_t)src_base, __ATOMIC_RELAXED);
        __atomic_store_n(&g_state->dpl_launch_degraded, 0, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __atomic_store_n(&g_state->dpl_launch_token, 1, __ATOMIC_RELEASE);
    }

    /* G2 attach: repair the legal one-entry publish-index lag (idempotent
       release store to the authoritative head sum), then either finish a
       committed EOF (finisher-only) or reposition the source and continue
       with executors. All validation already passed above. */
    if (attach_mode) {
        uint64_t H = att_P + (att_sentinel ? 1 : 0);
        if (att_lag == 1) {
            __atomic_store_n(&g_state->ingest_publish_idx, H, __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            /* Review-4: gen-1 may have died between head-commit
             * (crashpoint 10) and publish_idx store (11) -- or after
             * 11, before the indexer wake. Re-notify the terminal
             * node's indexer so it cannot sleep on a committed entry.
             * A spurious extra wake token is harmless (indexers
             * re-check their queue head). */
            if (att_term_node >= 0 && att_term_node < (int)allocated_num_nodes &&
                evfd_indexer_arr && evfd_indexer_arr[att_term_node] >= 0) {
                uint64_t one = 1;
                sys_write(evfd_indexer_arr[att_term_node], &one, 8);
            }
        }
        if (att_sentinel) {
            uint64_t eof_raw = __atomic_load_n(&g_state->ingest_eof_idx, __ATOMIC_ACQUIRE);
            if (eof_raw == ~(uint64_t)0) {
                __atomic_store_n(&g_state->ingest_eof_idx, H, __ATOMIC_RELEASE);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            }
            uint64_t blast = 999999;
            if (evfd_ingest_eof >= 0) sys_write(evfd_ingest_eof, &blast, 8);
            fr_dist_report(&c, fr_dist_report_path());
            free(c.claim_done); free(c.claim_off); free(c.claim_len); free(c.claim_node); free(c.stats);
            if (c.wake_r >= 0) close(c.wake_r);
            if (c.wake_w >= 0) close(c.wake_w);
            pthread_cond_destroy(&c.cv_input); pthread_cond_destroy(&c.cv_publish); pthread_cond_destroy(&c.cv_done);
            pthread_mutex_destroy(&c.mu); pthread_mutex_destroy(&c.splice_mu);
            return EXECUTION_SUCCESS;
        }
        if (lseek(infd, (off_t)att_B, SEEK_SET) < 0 ||
            lseek(infd, 0, SEEK_CUR) != (off_t)att_B) {
            free(c.claim_done); free(c.claim_off); free(c.claim_len); free(c.claim_node); free(c.stats);
            if (c.wake_r >= 0) close(c.wake_r);
            if (c.wake_w >= 0) close(c.wake_w);
            pthread_cond_destroy(&c.cv_input); pthread_cond_destroy(&c.cv_publish); pthread_cond_destroy(&c.cv_done);
            pthread_mutex_destroy(&c.mu); pthread_mutex_destroy(&c.splice_mu);
            return EXECUTION_FAILURE;
        }
    }

    pthread_t *threads = calloc((size_t)num_nodes, sizeof(pthread_t));
    struct fr_dist_worker *workers = calloc((size_t)num_nodes, sizeof(struct fr_dist_worker));
    int *created = calloc((size_t)num_nodes, sizeof(int));
    if (!threads || !workers || !created) { /* allocation failure */
        if (c.wake_r >= 0) close(c.wake_r);
        if (c.wake_w >= 0) close(c.wake_w);
        return EXECUTION_FAILURE;
    }

    int started = 0; int startup_fail = 0;
    for (int i = 0; i < num_nodes; i++) {
        workers[i].c = &c; workers[i].node = nodes[i]; workers[i].st = &c.stats[i];
        int rc = pthread_create(&threads[i], NULL, fr_dist_executor, &workers[i]);
        if (rc != 0) { startup_fail = 1; break; }   /* partial startup -> cancel + cleanup */
        created[i] = 1; started++;
    }
    if (startup_fail) {
        fr_dist_fail(&c);                            /* wake all; cancel in-flight */
        for (int i = 0; i < num_nodes; i++) if (created[i]) pthread_join(threads[i], NULL);
        free(threads); free(workers); free(created);
        free(c.claim_done); free(c.claim_off); free(c.claim_len); free(c.claim_node); free(c.stats);
        if (c.wake_r >= 0) close(c.wake_r);
        if (c.wake_w >= 0) close(c.wake_w);
        pthread_cond_destroy(&c.cv_input); pthread_cond_destroy(&c.cv_publish); pthread_cond_destroy(&c.cv_done);
        pthread_mutex_destroy(&c.mu); pthread_mutex_destroy(&c.splice_mu);
        return EXECUTION_FAILURE;
    }

    /* M3: DPL dispatch occurs BEFORE ordinary `num_nodes*2` `evfd_chunk_done` pre-seed; do required init exactly once.
       `evfd_chunk_done` `EFD_NONBLOCK|EFD_SEMAPHORE`,`sys_write(...,1)`,`POLLIN`,recheck; not synthetic-abort; reset drained at ring_init.
       G2 attach: skip — first-run tokens/state already exist; re-seeding is
       unproven and unnecessary (predicates recheck authoritative state). */
    if (!attach_mode) {
        uint64_t one = 1;
        for (int n = 0; n < c.global_num_nodes * 2; n++)
            if (evfd_chunk_done >= 0) sys_write(evfd_chunk_done, &one, 8);
    }

    /* join all persistent executors (they finish on EOF or cancellation) */
    for (int i = 0; i < num_nodes; i++) pthread_join(threads[i], NULL);

    /* M4: joined; close admission (eof); drain admitted; `next_publish==total_claims`; reconcile ordered publication. */
    int failed = __atomic_load_n(&c.failed, __ATOMIC_SEQ_CST) ||
                 atomic_load_relaxed(&state[0].emergency_abort);
    pthread_mutex_lock(&c.mu);
    /* R5-02: on limit_reached, executors may have allocated claims
     * past the cutoff that never commit (total_claims' monotonic-max
     * stamp includes them). The publishable frontier is
     * next_publish's contiguous committed prefix; clamp the
     * accounting target to it so the join validates what was
     * actually published, and EOF sentinel lands at next_publish. */
    if (__atomic_load_n(&c.limit_reached, __ATOMIC_RELAXED)) {
        c.total_claims = c.next_publish;
        /* uncommitted in-flight claims' bytes were never acquired
         * into totals (commit is the accounting point), except the
         * serialized-reader discard path which consumed-but-did-not-
         * count. total_acquired/total_materialized only count
         * committed claims, so they already match published_bytes
         * for the clamped frontier. */
    }
    fr_dist_publish_locked(&c, num_nodes);
    /* G2: cumulative accounting — published_bytes counter (seeded with B on
       attach) replaces the fresh-run sum over claim_len[0..total_claims),
       which would read uninitialized below-base slots after attach. */
    unsigned long published_bytes = __atomic_load_n(&c.published_bytes, __ATOMIC_RELAXED);
    if (!attach_mode && !c.claim_window && !__atomic_load_n(&c.limit_reached, __ATOMIC_RELAXED)) {
        /* Sized mode only: window slots are recycled, so the sum would
         * recount occupants. Window mode uses the atomic counter
         * (seeded B on attach; pipes never attach). */
        published_bytes = 0;
        for (unsigned long i = 0; i < c.total_claims; i++) published_bytes += c.claim_len[i];
    }
    /* R5-02 accounting race (measured JOINCHK): a claim can commit
     * (bytes counted in acquired/materialized) after the cutoff
     * lands but before the walker breaks -- committed-but-unpublished,
     * outside the clamped prefix. On the limit path the atomic
     * published_bytes counter (incremented only at publish) is the
     * truth; clamp totals to it so the sentinel offset and the
     * equality checks describe the published prefix. Unpublished
     * committed bytes sit beyond the sentinel offset, never read. */
    if (__atomic_load_n(&c.limit_reached, __ATOMIC_RELAXED)) {
        c.total_acquired = published_bytes;
        c.total_materialized = published_bytes;
    }
    if (c.total_acquired != c.total_materialized || c.total_materialized != published_bytes) failed = 1;
    if (c.next_publish != c.total_claims || c.published_count != c.total_claims || c.total_claims != c.next_publish) failed = 1;
    /* cancellation is NOT successful EOF; failure does NOT publish ordinary EOF. */
    failed = failed || __atomic_load_n(&c.cancelled, __ATOMIC_SEQ_CST) || __atomic_load_n(&c.failed, __ATOMIC_SEQ_CST);
    if (!failed && c.next_publish == c.total_claims) {
        /* ordinary production EOF sentinel + notifications (M3 backpressure applies to preceding data claims). */
        fr_dist_publish_eof(&c);
    } else {
        /* no successful EOF; existing fail-closed behavior; no synthetic `evfd_chunk_done`/`evfd_ingest_eof`. */
    }
    pthread_mutex_unlock(&c.mu);

    fr_dist_report(&c, fr_dist_report_path());

    /* restore memory policy on this thread (executors were separate threads) */
    unsigned long z = 0; syscall(__NR_set_mempolicy, MPOL_DEFAULT, &z, 0);

    free(threads); free(workers); free(created);
    free(c.claim_done); free(c.claim_off); free(c.claim_len); free(c.claim_node); free(c.stats);
    if (c.wake_r >= 0) close(c.wake_r);   /* close wake after all joined; before releasing ctx */
    if (c.wake_w >= 0) close(c.wake_w);
    pthread_cond_destroy(&c.cv_input); pthread_cond_destroy(&c.cv_publish); pthread_cond_destroy(&c.cv_done);
    pthread_mutex_destroy(&c.mu); pthread_mutex_destroy(&c.splice_mu);

    return failed ? EXECUTION_FAILURE : EXECUTION_SUCCESS;
}
