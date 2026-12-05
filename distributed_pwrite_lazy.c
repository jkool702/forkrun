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

#define FR_DIST_MODE_NAME "distributed-pwrite-lazy"
#define FR_DIST_DEFAULT_Q (2u * 1024u * 1024u) /* provisional; production 2MiB base; NOT 256KiB */
#define FR_DIST_MAX_NODES FR_MAX_LOGICAL_NODES

#ifndef __NR_set_mempolicy
#define __NR_set_mempolicy 238
#endif
#ifndef MPOL_BIND
#define MPOL_BIND 1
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
};

struct fr_dist_ctx {
    int infd;
    int outfd;
    int num_nodes;
    int *nodes;                 /* selected eligible logical nodes */
    unsigned long Q;
    /* shared ordered input acquisition + claim */
    unsigned long next_claim;   /* atomic FAA */
    unsigned long input_turn;   /* ordered input acquisition ticket */
    unsigned long eof_claim;    /* first claim at/after EOF; ~0 if none */
    int eof_seen;
    int cancelled;
    int failed;
    /* ordered publication reorder buffer */
    unsigned long next_publish; /* claim order */
    int *claim_done;            /* size = capacity */
    unsigned long *claim_off;   /* global raw_offset per claim */
    unsigned long *claim_len;
    int *claim_node;            /* assigned target_node per claim */
    unsigned long published_count;
    unsigned long capacity;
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
};

static unsigned long fr_dist_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)ts.tv_sec * 1000000000ul + (unsigned long)ts.tv_nsec;
}

static void fr_dist_wake_all(struct fr_dist_ctx *c) {
    pthread_mutex_lock(&c->mu);
    c->cancelled = 1;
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
static long fr_dist_read_full(int fd, unsigned char *buf, unsigned long want) {
    unsigned long got = 0;
    while (got < want) {
        ssize_t n = read(fd, buf + got, (size_t)(want - got));
        if (n == 0) break;                 /* EOF */
        if (n < 0) {
            if (errno == EINTR) continue;  /* signal interruption */
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;                     /* input error / broken pipe */
        }
        got += (unsigned long)n;           /* short pipe reads accumulated */
    }
    return (long)got;
}

/* robust pwrite: partial writes + EINTR; global offset; no lseek; no writes outside */
static int fr_dist_pwrite_full(int fd, const unsigned char *buf, unsigned long len,
                               unsigned long off) {
    unsigned long done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, buf + done, (size_t)(len - done), (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;                 /* signal */
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (errno == ENOSPC || errno == ENOMEM) { /* retry like production */
                struct timespec ts = {0, 10000000}; nanosleep(&ts, NULL); continue;
            }
            return -1;                                    /* unrecoverable write error */
        }
        if (n == 0) return -1;                            /* no progress */
        done += (unsigned long)n;                         /* partial write */
    }
    return 0;
}

/* exactly-once thread-local NUMA policy + affinity. no mbind. no silent fallback. */
static int fr_dist_setup_node(struct fr_dist_ctx *c, int node, struct fr_dist_node_stat *st) {
    int phys = node;
    if (g_logical_to_phys_map && node >= 0 && node < c->num_nodes)
        phys = g_logical_to_phys_map[node];

    /* affinity once: node-local eligible CPUs ∩ original; readback; fail-closed */
    cpu_set_t orig, node_set, want;
    CPU_ZERO(&orig); CPU_ZERO(&node_set); CPU_ZERO(&want);
    if (sched_getaffinity(0, sizeof(orig), &orig) != 0) return -1;
    {
        char path[256]; snprintf(path, sizeof(path),
            "/sys/devices/system/node/node%d/cpulist", phys);
        int fd = open(path, O_RDONLY);
        if (fd < 0) return -1;
        char buf[1024] = {0}; ssize_t n = read(fd, buf, sizeof(buf) - 1); close(fd);
        if (n <= 0) return -1;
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
    if (!found) return -1;                       /* no eligible CPU on node ∩ original */
    if (sched_setaffinity(0, sizeof(want), &want) != 0) return -1;
    cpu_set_t rb; CPU_ZERO(&rb);
    if (sched_getaffinity(0, sizeof(rb), &rb) != 0) return -1;
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++)
        if (CPU_ISSET(cpu, &want) && !CPU_ISSET(cpu, &rb)) return -1;
    st->affinity_ok = 1;

    /* thread-local memory policy EXACTLY ONCE at startup; no per-claim; no mbind */
    unsigned long mask = 0;
    if (phys >= 0 && phys < (int)(sizeof(unsigned long) * 8)) mask = 1ul << phys;
    int rc = (int)syscall(__NR_set_mempolicy, MPOL_BIND, &mask, (unsigned long)(sizeof(unsigned long) * 8));
    st->set_mempolicy_calls++;
    if (rc != 0) return -1;                       /* no silent UMA / different-policy fallback */
    st->mempolicy_ok = 1;
#ifdef __NR_get_mempolicy
    {
        int mode = -1; unsigned long outmask = 0; unsigned long maxnode = sizeof(unsigned long) * 8;
        /* readback policy established (NOT proof of physical page placement) */
        if (syscall(__NR_get_mempolicy, &mode, &outmask, maxnode, 0 /*MPOL_F_NODE?*/, 0) == 0) {
            if (mode != MPOL_BIND) return -1;     /* fail-closed */
        }
        /* readback unavailable => not proof; successful set_mempolicy already required */
    }
#endif
    return 0;
}

/* reuse production ordered publication; no premature; reorder to claim order */
static void fr_dist_publish_locked(struct fr_dist_ctx *c, int num_nodes) {
    while (c->next_publish < c->total_claims && c->claim_done[c->next_publish]) {
        unsigned long i = c->next_publish;
        unsigned long raw_off = c->claim_off[i];
        unsigned long raw_len = c->claim_len[i];
        int target = c->claim_node[i];
        if (target < 0) target = 0;
        if (num_nodes > 0) target %= num_nodes;

        uint64_t major = i; /* production current_major == claim order */
        struct ChunkMeta *meta = &g_state->meta_ring[major & META_RING_MASK];
        meta->raw_offset = raw_off;
        meta->raw_length = raw_len;
        meta->target_node = (uint32_t)target;
        meta->major_id = major;
        atomic_store_relaxed(&meta->actual_end, 0);
        atomic_store_relaxed(&meta->cum_lines, 0);

        struct SharedState *t_state = &state[target];
        uint64_t q_idx = __atomic_load_n(&t_state->chunk_queue_head, __ATOMIC_RELAXED);
        t_state->chunk_queue[q_idx & META_RING_MASK] = major;
        __atomic_store_n(&t_state->chunk_queue_head, q_idx + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&g_state->ingest_publish_idx, major + 1, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __atomic_fetch_add(&t_state->stats_chunks_assigned, 1, __ATOMIC_RELAXED);
        uint64_t w = __atomic_load_n(&t_state->indexer_waiters, __ATOMIC_RELAXED);
        if (w > 0 && evfd_indexer_arr && evfd_indexer_arr[target] >= 0) {
            uint64_t one = 1; sys_write(evfd_indexer_arr[target], &one, 8);
        }
        c->next_publish++;
        c->published_count++;
    }
    pthread_cond_broadcast(&c->cv_publish);
    if (c->next_publish >= c->total_claims) pthread_cond_broadcast(&c->cv_done);
}

struct fr_dist_worker { struct fr_dist_ctx *c; int node; struct fr_dist_node_stat *st; };

static void *fr_dist_executor(void *arg) {
    struct fr_dist_worker *wk = (struct fr_dist_worker *)arg;
    struct fr_dist_ctx *c = wk->c; int node = wk->node; struct fr_dist_node_stat *st = wk->st;
    st->node = node; st->started = 1;

    if (fr_dist_setup_node(c, node, st) != 0) { fr_dist_fail(c); return NULL; }

    unsigned char *staging = malloc(c->Q ? c->Q : FR_DIST_DEFAULT_Q);
    if (!staging) { fr_dist_fail(c); return NULL; }

    while (!__atomic_load_n(&c->cancelled, __ATOMIC_SEQ_CST) &&
           !atomic_load_relaxed(&state[0].emergency_abort)) {
        /* claim via atomic_fetch_add; claim assignment = FAA order, NOT round-robin */
        unsigned long i = __atomic_fetch_add(&c->next_claim, 1, __ATOMIC_SEQ_CST);

        /* known total: don't claim past EOF */
        if (c->total_known != ~0ul && i * c->Q >= c->total_known) break;

        /* cancel speculative claims once EOF discovered */
        if (__atomic_load_n(&c->eof_seen, __ATOMIC_SEQ_CST) &&
            __atomic_load_n(&c->eof_claim, __ATOMIC_SEQ_CST) != ~0ul &&
            i >= __atomic_load_n(&c->eof_claim, __ATOMIC_SEQ_CST)) break;

        /* ---- ordered input acquisition ---- */
        pthread_mutex_lock(&c->mu);
        while (c->input_turn != i && !c->cancelled && !c->failed) {
            if (pthread_cond_wait(&c->cv_input, &c->mu) != 0) { c->cancelled = 1; break; }
        }
        if (c->cancelled || c->failed) { pthread_mutex_unlock(&c->mu); break; }

        unsigned long raw_off = i * c->Q;
        unsigned long want = c->Q;
        if (c->total_known != ~0ul) {
            if (raw_off >= c->total_known) { /* cancel */ pthread_mutex_unlock(&c->mu); break; }
            if (raw_off + want > c->total_known) want = c->total_known - raw_off;
        }

        unsigned long t0 = fr_dist_now_ns();
        long got = fr_dist_read_full(c->infd, staging, want);
        if (got < 0) {                              /* input error / broken pipe */
            st->write_failures++; c->total_write_failures++;
            pthread_mutex_unlock(&c->mu); fr_dist_fail(c); break;
        }
        unsigned long len = (unsigned long)got;

        /* rigorous EOF; partial final claim; no zero-byte slots; cancel in-flight */
        if (len == 0) {                             /* EOF claim */
            __atomic_store_n(&c->eof_seen, 1, __ATOMIC_SEQ_CST);
            __atomic_store_n(&c->eof_claim, i, __ATOMIC_SEQ_CST);
            __atomic_store_n(&c->total_claims, i, __ATOMIC_SEQ_CST); /* claims [0,i) valid */
            c->input_turn++;
            pthread_cond_broadcast(&c->cv_input);
            pthread_mutex_unlock(&c->mu);
            /* wake ordered publisher to finish */
            pthread_mutex_lock(&c->mu); pthread_cond_broadcast(&c->cv_publish); pthread_cond_broadcast(&c->cv_done); pthread_mutex_unlock(&c->mu);
            break;
        }
        if (len < want) {                           /* partial final claim / EOF tail */
            __atomic_store_n(&c->eof_seen, 1, __ATOMIC_SEQ_CST);
            __atomic_store_n(&c->eof_claim, i + 1, __ATOMIC_SEQ_CST);
            __atomic_store_n(&c->total_claims, i + 1, __ATOMIC_SEQ_CST);
        }
        unsigned long t1 = fr_dist_now_ns();

        /* associate bytes with claim; RELEASE input order BEFORE pwrite */
        /* capacity sized to total_claims; index directly; no overlapping claims */
        c->claim_off[i] = raw_off; c->claim_len[i] = len;
        /* target_node recorded for publication; not used for backing storage */
        int target = (int)(i % (unsigned long)(c->num_nodes > 0 ? c->num_nodes : 1));
        c->claim_node[i] = target;
        c->input_turn++;
        pthread_cond_broadcast(&c->cv_input);
        pthread_mutex_unlock(&c->mu);

        st->claims_acquired++; st->bytes_acquired += len; st->input_ns += (t1 - t0);
        __atomic_fetch_add(&c->total_acquired, len, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&c->total_claims, 1, __ATOMIC_SEQ_CST);

        /* ---- independent ordered-destination materialization: pwrite_lazy ---- */
        unsigned long t2 = fr_dist_now_ns();
        if (fr_dist_pwrite_full(c->outfd, staging, len, raw_off) != 0) {
            st->write_failures++; c->total_write_failures++;
            fr_dist_fail(c); break;                 /* no incomplete publish; wake all */
        }
        unsigned long t3 = fr_dist_now_ns();
        st->bytes_materialized += len; st->materialize_ns += (t3 - t2);
        __atomic_fetch_add(&c->total_materialized, len, __ATOMIC_SEQ_CST);

        /* no hole-punch here; production ring_fallow reclaims after consume+reclaim */

        /* mark done + ordered publication (no premature publication) */
        pthread_mutex_lock(&c->mu);
        c->claim_done[i] = 1;
        fr_dist_publish_locked(c, c->num_nodes);
        pthread_mutex_unlock(&c->mu);
    }

    free(staging);
    pthread_mutex_lock(&c->mu);
    pthread_cond_broadcast(&c->cv_input); pthread_cond_broadcast(&c->cv_publish); pthread_cond_broadcast(&c->cv_done);
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

/* instrumentation + honest reporting (diagnostic; not hot-path placement proof) */
static void fr_dist_report(struct fr_dist_ctx *c, const char *out_env) {
    /* `move_pages`/NUMA-map placement is provided outside hot path where platform permits;
       requested vs established policy vs OBSERVED physical page placement are distinct;
       get_mempolicy readback != physical locality; fake-NUMA != physical. */
    if (!out_env) return;
    FILE *f = fopen(out_env, "w"); if (!f) return;
    fprintf(f, "{\"mode\":\"%s\",\"executor_count\":%d,\"num_nodes\":%d,\"Q\":%lu,"
               "\"total_claims\":%lu,\"total_acquired\":%lu,\"total_materialized\":%lu,"
               "\"total_write_failures\":%lu,\"cancelled\":%d,\"failed\":%d,"
               "\"set_mempolicy_success_total\":%lu,\"one_shared_memfd\":true,"
               "\"no_mbind\":true,\"no_per_claim_policy\":true,\"pwrite_lazy\":true,"
               "\"ordered_input_acquisition\":true,\"ordered_publication\":true,\"nodes\":[",
               FR_DIST_MODE_NAME, c->num_nodes, c->num_nodes, c->Q,
               c->total_claims, c->total_acquired, c->total_materialized,
               c->total_write_failures, c->cancelled, c->failed, (unsigned long)0);
    unsigned long sp = 0; for (int i = 0; i < c->num_nodes; i++) sp += (unsigned long)c->stats[i].set_mempolicy_calls;
    /* rewrite header total properly */
    rewind(f);
    fprintf(f, "{\"mode\":\"%s\",\"executor_count\":%d,\"num_nodes\":%d,\"Q\":%lu,"
               "\"total_claims\":%lu,\"total_acquired\":%lu,\"total_materialized\":%lu,"
               "\"total_write_failures\":%lu,\"cancelled\":%d,\"failed\":%d,"
               "\"set_mempolicy_success_total\":%lu,\"one_shared_memfd\":true,"
               "\"no_mbind\":true,\"no_per_claim_policy\":true,\"pwrite_lazy\":true,"
               "\"ordered_input_acquisition\":true,\"ordered_publication\":true,\"nodes\":[",
               FR_DIST_MODE_NAME, c->num_nodes, c->num_nodes, c->Q,
               c->total_claims, c->total_acquired, c->total_materialized,
               c->total_write_failures, c->cancelled, c->failed, sp);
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
    fprintf(f, "],\"placement_note\":\"requested!=established!=observed; move_pages diagnostic "
               "outside hot path; fake-NUMA not physical locality\"}\n");
    fclose(f);
}

static int ring_numa_ingest_distributed_pwrite_lazy_main(int argc, char **argv) {
    /* args: infd outfd num_nodes [ordered] [mode] [nodes-csv] [claim-quantum] */
    if (argc < 4) return EXECUTION_FAILURE;
    int infd = atoi(argv[1]); int outfd = atoi(argv[2]); int num_nodes = atoi(argv[3]);
    if (infd < 0 || outfd < 0) return EXECUTION_FAILURE;

    /* explicit opt-in only */
    const char *mode = (argc >= 5 && argv[4] && argv[4][0]) ? argv[4] : get_string_value("FORKRUN_NUMA_INGEST");
    if (!mode || strcmp(mode, FR_DIST_MODE_NAME) != 0) return EXECUTION_FAILURE;

    /* user-selectable node subset; default available nodes; invalid => clear error, fail safe */
    int nodes[FR_DIST_MAX_NODES]; int n_nodes = 0;
    const char *nodes_csv = (argc >= 6 && argv[5]) ? argv[5] : get_string_value("FORKRUN_NUMA_INGEST_NODES");
    if (nodes_csv && nodes_csv[0]) {
        char tmp[1024]; snprintf(tmp, sizeof(tmp), "%s", nodes_csv); char *save = NULL;
        for (char *t = strtok_r(tmp, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char *end = NULL; long v = strtol(t, &end, 10);
            if (end == t || v < 0 || v >= FR_DIST_MAX_NODES) return EXECUTION_FAILURE; /* invalid */
            /* duplicate check */
            for (int k = 0; k < n_nodes; k++) if (nodes[k] == (int)v) return EXECUTION_FAILURE;
            if (n_nodes >= FR_DIST_MAX_NODES) return EXECUTION_FAILURE;
            nodes[n_nodes++] = (int)v;
        }
    }
    if (n_nodes == 0) {
        int requested = num_nodes > 0 ? num_nodes : 1;
        if (requested > FR_DIST_MAX_NODES) requested = FR_DIST_MAX_NODES;
        for (int i = 0; i < requested; i++) nodes[n_nodes++] = i;
    }
    num_nodes = n_nodes;

    unsigned long Q = FR_DIST_DEFAULT_Q;
    const char *qs = (argc >= 7 && argv[6]) ? argv[6] : get_string_value("FORKRUN_NUMA_INGEST_CLAIM");
    if (qs && qs[0]) { char *e = NULL; unsigned long v = strtoul(qs, &e, 0); if (e != qs && v >= 1) Q = v; }
    if (Q < 1) Q = 1;
    /* independent of downstream worker batch + Python producer write */

    struct stat st; unsigned long total = ~0ul;
    if (fstat(infd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) total = (unsigned long)st.st_size;

    /* capacity: known total claims + slack; unknown stream bounded growth simplified */
    unsigned long capacity = (total != ~0ul ? total / Q + (total % Q ? 1 : 0) + 2 : (1ul << 20)) + 2;
    if (capacity < 16) capacity = 16;

    struct fr_dist_ctx c; memset(&c, 0, sizeof(c));
    c.infd = infd; c.outfd = outfd; c.num_nodes = num_nodes; c.Q = Q; c.total_known = total;
    c.next_claim = 0; c.input_turn = 0; c.eof_claim = ~0ul; c.next_publish = 0; c.total_claims = 0;
    c.cancelled = 0; c.failed = 0; c.capacity = capacity; c.published_count = 0;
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
    if (pthread_cond_init(&c.cv_input, NULL) != 0 ||
        pthread_cond_init(&c.cv_publish, NULL) != 0 ||
        pthread_cond_init(&c.cv_done, NULL) != 0) { /* sync failure */ return EXECUTION_FAILURE; }

    pthread_t *threads = calloc((size_t)num_nodes, sizeof(pthread_t));
    struct fr_dist_worker *workers = calloc((size_t)num_nodes, sizeof(struct fr_dist_worker));
    int *created = calloc((size_t)num_nodes, sizeof(int));
    if (!threads || !workers || !created) { /* allocation failure */ return EXECUTION_FAILURE; }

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
        return EXECUTION_FAILURE;
    }

    /* join all persistent executors (they finish on EOF or cancellation) */
    for (int i = 0; i < num_nodes; i++) pthread_join(threads[i], NULL);

    /* drain ordered publication for completed claims; no premature publication */
    pthread_mutex_lock(&c.mu);
    fr_dist_publish_locked(&c, num_nodes);
    /* EOF propagation + totals == acquired==materialized (no zeros/dups) */
    pthread_mutex_unlock(&c.mu);

    int failed = __atomic_load_n(&c.failed, __ATOMIC_SEQ_CST) ||
                 atomic_load_relaxed(&state[0].emergency_abort);
    unsigned long published_bytes = 0; for (unsigned long i = 0; i < c.total_claims; i++) published_bytes += c.claim_len[i];
    if (c.total_acquired != c.total_materialized || c.total_materialized != published_bytes) failed = 1;

    /* existing EOF semantics + signal wake; not ftruncate-to-hide; no reclaim before consume */
    for (int n = 0; n < num_nodes; n++)
        __atomic_store_n(&state[n].ingest_complete, 1, __ATOMIC_SEQ_CST);
    uint64_t blast = 999999;
    if (evfd_ingest_eof >= 0) sys_write(evfd_ingest_eof, &blast, 8);
    if (evfd_chunk_done >= 0) sys_write(evfd_chunk_done, &blast, 8);

    fr_dist_report(&c, get_string_value("FORKRUN_NUMA_INGEST_REPORT"));

    /* restore memory policy on this thread (executors were separate threads) */
    unsigned long z = 0; syscall(__NR_set_mempolicy, MPOL_DEFAULT, &z, 0);

    free(threads); free(workers); free(created);
    free(c.claim_done); free(c.claim_off); free(c.claim_len); free(c.claim_node); free(c.stats);
    pthread_cond_destroy(&c.cv_input); pthread_cond_destroy(&c.cv_publish); pthread_cond_destroy(&c.cv_done);
    pthread_mutex_destroy(&c.mu);

    return failed ? EXECUTION_FAILURE : EXECUTION_SUCCESS;
}
