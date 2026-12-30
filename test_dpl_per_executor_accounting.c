/* test_dpl_per_executor_accounting.c
 *
 * WO-DPL-PER-EXECUTOR-ACCOUNTING deterministic correctness matrix.
 *
 * Includes the production distributed_pwrite_lazy.c (with the test-only
 * FR_DIST_TEST_STUB_SETUP placement seam) and drives its real
 * ring_numa_ingest_distributed_pwrite_lazy_main() entry point.
 *
 * Covers:
 *   - empty regular file
 *   - single chunk / partial final chunk
 *   - multi-chunk + multi-executor
 *   - non-contiguous logical shards (global space > selected set)
 *   - high executor/shard concurrency (16 executors)
 *   - zero-copy pread-only transfer path
 *   - unknown-size pipe input (window mode)
 *   - normal EOF sentinel exact raw_offset (and empty-file sentinel)
 *   - cutoff/limit prefix clamp (single and multiple executors)
 *   - executor failure after acquisition before materialization
 *   - external cancellation while blocked on input
 *   - attach/restart with nonzero inherited byte offset (continuation)
 *   - attach finisher on an already-published sentinel (baseline only)
 *   - report totals vs sum(per-executor stats) vs published/meta bytes
 *     reconciliation (both overcount and undercount fail the exact
 *     expectations / equality checks).
 *
 * Build:
 *   gcc -O1 -g -Wall -Wextra -pthread -DFR_DIST_TEST_STUB_SETUP \
 *       -I. test_dpl_per_executor_accounting.c -o /tmp/test_dpl_per_executor_accounting
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <limits.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>

#define EXECUTION_FAILURE 1
#define EXECUTION_SUCCESS 0
#define META_RING_SIZE 4096
#define META_RING_MASK (META_RING_SIZE - 1)
#define FR_MINOR_MASK ((1ULL << 22) - 1ULL)
#define FR_MAX_LOGICAL_NODES 512
#define atomic_load_relaxed(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define atomic_load_acquire(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define atomic_store_relaxed(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define atomic_store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

struct ChunkMeta {
    uint64_t raw_offset, raw_length;
    uint32_t target_node;
    uint64_t major_id;
    volatile uint64_t actual_end;
    volatile uint64_t cum_lines;
};

struct SharedState {
    uint64_t chunk_queue_head;
    uint64_t chunk_ready_head;
    uint64_t chunk_queue_tail;
    uint64_t chunk_queue[META_RING_SIZE];
    uint64_t indexer_major;
    uint64_t scan_claim_major;
    uint64_t read_idx;
    uint64_t write_idx;
    uint64_t total_lines_consumed;
    uint32_t active_waiters;
    uint64_t active_workers;
    uint64_t global_scanned;
    uint64_t tail_idx;
    uint8_t scanner_finished;
    uint8_t fallow_active;
    uint8_t ingest_complete;
    uint8_t emergency_abort;
    uint8_t escrow_pending;
    uint32_t indexer_waiters;
    uint32_t meta_waiters;
    uint64_t min_idx;
    uint64_t cfg_w_start;
    uint64_t cfg_w_max;
    uint64_t cfg_batch_start;
    uint64_t cfg_batch_max;
    uint64_t cfg_limit;
    uint64_t cfg_chunk_bytes;
    uint64_t cfg_line_max;
    int64_t cfg_timeout_us;
    uint8_t mode_byte;
    uint8_t fixed_workers;
    uint8_t fixed_batch;
    uint8_t numa_enabled;
    uint8_t exact_lines;
    uint8_t cfg_delim;
    uint32_t cfg_halt_count;
    uint32_t cfg_halt_pct;
    uint64_t current_batch_size;
    uint64_t uma_ingest_offset;
    uint64_t total_lines_scanned;
    uint64_t stats_chunks_assigned;
    uint64_t stats_chunks_processed;
    uint64_t stats_chunks_i_stole;
    uint64_t stats_chunks_stolen_from_me;
    uint64_t current_stall_meter;
    uint64_t current_starve_meter;
    uint32_t chunk_buffer_limit;
};

struct GlobalState {
    uint64_t ingest_publish_idx;
    uint64_t ingest_eof_idx;
    uint8_t abort_reason;
    uint8_t is_resume_mode;
    uint32_t resumed_dummy;
    uint64_t limit_cutoff_major;
    struct ChunkMeta meta_ring[META_RING_SIZE];
    uint64_t dpl_launch_token;
    uint64_t dpl_launch_infd;
    uint64_t dpl_launch_outfd;
    uint64_t dpl_launch_global_nodes;
    uint64_t dpl_launch_q;
    uint64_t dpl_launch_mode_code;
    uint64_t dpl_launch_zero_copy;
    uint64_t dpl_launch_src_base;
    uint64_t dpl_launch_degraded;
    uint64_t dpl_launch_selected_mask[8];
};

static struct SharedState *state = NULL;
static struct GlobalState *g_state = NULL;
static int *evfd_indexer_arr = NULL;
static int evfd_ingest_eof = -1;
static int evfd_chunk_done = -1;
static int evfd_ingest_data = -1;
static uint32_t allocated_num_nodes = FR_MAX_LOGICAL_NODES;
static uint32_t *g_logical_to_phys_map = NULL;
static uint8_t g_numa_blind = 0;

static ssize_t sys_read(int fd, void *buf, size_t count) {
    ssize_t r;
    do { r = read(fd, buf, count); } while (r < 0 && errno == EINTR);
    return r;
}
static ssize_t sys_write(int fd, const void *buf, size_t count) {
    ssize_t w;
    do { w = write(fd, buf, count); } while (w < 0 && errno == EINTR);
    return w;
}
static const char *get_string_value(const char *s) { (void)s; return NULL; }
static void pull_fire_alarm_reason(uint8_t reason) {
    (void)reason;
    if (state) __atomic_store_n(&state[0].emergency_abort, 1, __ATOMIC_SEQ_CST);
}

#include "distributed_pwrite_lazy.c"

static int fails = 0;
#define CHECK(c, ...) do { \
    if (!(c)) { \
        fprintf(stderr, "FAIL %s:%d ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        fails++; \
    } \
} while (0)

static void timeout_handler(int sig) {
    (void)sig;
    static const char msg[] = "dpl accounting test WATCHDOG\n";
    (void)!write(2, msg, sizeof(msg) - 1);
    _exit(124);
}

static void make_temp_path(char *out, size_t cap, const char *tag) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(out, cap, "%s/dplacc-%s-XXXXXX", tmp, tag);
}

static int make_temp_file(char *path, size_t cap, const char *tag) {
    make_temp_path(path, cap, tag);
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp(%s): %s", path, strerror(errno));
    return fd;
}

static int memfd_or_temp(void) {
    int fd = (int)syscall(SYS_memfd_create, "dpl_acc_out", 0);
    if (fd >= 0) return fd;
    char p[512];
    int t = make_temp_file(p, sizeof(p), "out");
    if (t >= 0) { unlink(p); return t; }
    return -1;
}

static void write_all(int fd, const unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            CHECK(0, "write: %s", strerror(errno));
            return;
        }
        off += (size_t)n;
    }
}

static int read_fd_all(int fd, unsigned char **out, size_t *outlen) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    size_t cap = st.st_size > 0 ? (size_t)st.st_size : 64;
    unsigned char *buf = malloc(cap + 1);
    if (!buf) return -1;
    size_t used = 0;
    for (;;) {
        if (used == cap) {
            cap = cap ? cap * 2 : 64;
            unsigned char *nb = realloc(buf, cap + 1);
            if (!nb) { free(buf); return -1; }
            buf = nb;
        }
        ssize_t n = pread(fd, buf + used, cap - used, (off_t)used);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf); return -1;
        }
        if (n == 0) break;
        used += (size_t)n;
        if ((size_t)st.st_size > 0 && used >= (size_t)st.st_size) break;
    }
    buf[used] = 0;
    *out = buf; *outlen = used;
    return 0;
}

static char *read_text_file(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    unsigned char *buf = NULL; size_t len = 0;
    int rc = read_fd_all(fd, &buf, &len);
    close(fd);
    if (rc != 0) return NULL;
    return (char *)buf;
}

/* find "key": and parse unsigned decimal; occurrence 0-based */
static int json_get_u64(const char *json, const char *key, int occurrence,
                        unsigned long long *out) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = json;
    for (int k = 0; k <= occurrence; k++) {
        p = strstr(p, pat);
        if (!p) return -1;
        if (k != occurrence) p += strlen(pat);
    }
    p += strlen(pat);
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return -1;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(p, &end, 10);
    if (end == p || errno == ERANGE) return -1;
    *out = v;
    return 0;
}

static int json_sum_u64(const char *json, const char *key,
                        unsigned long long *sum, int *count) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = json;
    unsigned long long s = 0;
    int n = 0;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        while (*p == ' ') p++;
        if (*p < '0' || *p > '9') return -1;
        char *end = NULL;
        errno = 0;
        s += strtoull(p, &end, 10);
        if (end == p || errno == ERANGE) return -1;
        n++;
    }
    *sum = s; *count = n;
    return 0;
}

struct report_view {
    unsigned long long executor_count, num_nodes, q;
    unsigned long long total_claims, total_acquired, total_materialized;
    unsigned long long total_write_failures, cancelled, failed;
    unsigned long long attach_mode, claim_base, claim_origin;
    unsigned long long node_bytes_acquired, node_bytes_materialized;
    unsigned long long node_claims_acquired;
    int node_count;
};

static int parse_report(const char *json, struct report_view *r) {
    memset(r, 0, sizeof(*r));
    int acq_n = 0, mat_n = 0, clm_n = 0;
    if (json_get_u64(json, "executor_count", 0, &r->executor_count) != 0) return -1;
    if (json_get_u64(json, "num_nodes", 0, &r->num_nodes) != 0) return -1;
    if (json_get_u64(json, "Q", 0, &r->q) != 0) return -1;
    if (json_get_u64(json, "total_claims", 0, &r->total_claims) != 0) return -1;
    if (json_get_u64(json, "total_acquired", 0, &r->total_acquired) != 0) return -1;
    if (json_get_u64(json, "total_materialized", 0, &r->total_materialized) != 0) return -1;
    if (json_get_u64(json, "total_write_failures", 0, &r->total_write_failures) != 0) return -1;
    if (json_get_u64(json, "cancelled", 0, &r->cancelled) != 0) return -1;
    if (json_get_u64(json, "failed", 0, &r->failed) != 0) return -1;
    if (json_get_u64(json, "attach_mode", 0, &r->attach_mode) != 0) return -1;
    if (json_get_u64(json, "claim_base", 0, &r->claim_base) != 0) return -1;
    if (json_get_u64(json, "claim_origin", 0, &r->claim_origin) != 0) return -1;
    if (json_sum_u64(json, "bytes_acquired", &r->node_bytes_acquired, &acq_n) != 0) return -1;
    if (json_sum_u64(json, "bytes_materialized", &r->node_bytes_materialized, &mat_n) != 0) return -1;
    if (json_sum_u64(json, "claims_acquired", &r->node_claims_acquired, &clm_n) != 0) return -1;
    if (acq_n != mat_n || acq_n != clm_n) return -1;
    r->node_count = acq_n;
    return 0;
}

static void check_report_common(const char *name, const struct report_view *r,
                                int executors, unsigned long long q,
                                unsigned long long claims,
                                unsigned long long acquired,
                                unsigned long long materialized,
                                unsigned long long node_acq,
                                unsigned long long node_mat,
                                unsigned long long node_claims,
                                unsigned long long attach_mode,
                                unsigned long long claim_base,
                                unsigned long long claim_origin) {
    CHECK(r->executor_count == (unsigned long long)executors,
          "%s: executor_count=%llu expected=%d", name, r->executor_count, executors);
    CHECK(r->num_nodes == (unsigned long long)executors,
          "%s: num_nodes=%llu expected=%d", name, r->num_nodes, executors);
    CHECK(r->q == q, "%s: Q=%llu expected=%llu", name, r->q, q);
    CHECK(r->node_count == executors,
          "%s: report node count=%d expected=%d", name, r->node_count, executors);
    CHECK(r->total_claims == claims,
          "%s: total_claims=%llu expected=%llu", name, r->total_claims, claims);
    CHECK(r->total_acquired == acquired,
          "%s: total_acquired=%llu expected=%llu", name, r->total_acquired, acquired);
    CHECK(r->total_materialized == materialized,
          "%s: total_materialized=%llu expected=%llu", name, r->total_materialized, materialized);
    CHECK(r->node_bytes_acquired == node_acq,
          "%s: sum(node.bytes_acquired)=%llu expected=%llu", name,
          r->node_bytes_acquired, node_acq);
    CHECK(r->node_bytes_materialized == node_mat,
          "%s: sum(node.bytes_materialized)=%llu expected=%llu", name,
          r->node_bytes_materialized, node_mat);
    CHECK(r->node_claims_acquired == node_claims,
          "%s: sum(node.claims_acquired)=%llu expected=%llu", name,
          r->node_claims_acquired, node_claims);
    CHECK(r->attach_mode == attach_mode,
          "%s: attach_mode=%llu expected=%llu", name, r->attach_mode, attach_mode);
    CHECK(r->claim_base == claim_base,
          "%s: claim_base=%llu expected=%llu", name, r->claim_base, claim_base);
    CHECK(r->claim_origin == claim_origin,
          "%s: claim_origin=%llu expected=%llu", name, r->claim_origin, claim_origin);
    CHECK(r->node_bytes_acquired == r->node_bytes_materialized,
          "%s: per-executor acquired(%llu) != materialized(%llu)", name,
          r->node_bytes_acquired, r->node_bytes_materialized);
}

/* ---- shared-state scaffolding ---- */
struct test_env {
    struct GlobalState *gs;
    struct SharedState *ss;
    int *evfd_indexer;
    int gn;
};

static void env_init(struct test_env *e, int gn) {
    memset(e, 0, sizeof(*e));
    e->gn = gn;
    e->gs = calloc(1, sizeof(*e->gs));
    e->ss = calloc((size_t)gn, sizeof(*e->ss));
    e->evfd_indexer = calloc((size_t)gn, sizeof(int));
    CHECK(e->gs && e->ss && e->evfd_indexer, "env alloc gn=%d", gn);
    e->gs->ingest_eof_idx = ~(uint64_t)0;
    for (int n = 0; n < gn; n++) {
        e->ss[n].chunk_buffer_limit = 4096;
        e->evfd_indexer[n] = -1;
    }
    g_state = e->gs;
    state = e->ss;
    evfd_indexer_arr = e->evfd_indexer;
    evfd_ingest_eof = -1;
    evfd_chunk_done = -1;
    evfd_ingest_data = -1;
}

static void env_fini(struct test_env *e) {
    free(e->gs); free(e->ss); free(e->evfd_indexer);
    e->gs = NULL; e->ss = NULL; e->evfd_indexer = NULL;
    g_state = NULL; state = NULL; evfd_indexer_arr = NULL;
    evfd_ingest_eof = -1; evfd_chunk_done = -1;
}

struct pump_ctx {
    int gn;
    int evfd;
    volatile int stop;
    pthread_t th;
    int started;
};

static void *pump_main(void *arg) {
    struct pump_ctx *p = (struct pump_ctx *)arg;
    while (!__atomic_load_n(&p->stop, __ATOMIC_RELAXED)) {
        int did = 0;
        for (int n = 0; n < p->gn; n++) {
            uint64_t h = __atomic_load_n(&state[n].chunk_queue_head, __ATOMIC_ACQUIRE);
            uint64_t t = __atomic_load_n(&state[n].chunk_queue_tail, __ATOMIC_RELAXED);
            if (h > t) {
                __atomic_store_n(&state[n].chunk_queue_tail, h, __ATOMIC_RELEASE);
                __atomic_store_n(&state[n].chunk_ready_head, h, __ATOMIC_RELEASE);
                did = 1;
            }
        }
        if (did && p->evfd >= 0) {
            uint64_t one = 1;
            ssize_t r = write(p->evfd, &one, sizeof(one));
            (void)r;
        }
        sched_yield();
    }
    return NULL;
}

static void pump_start(struct pump_ctx *p, int gn) {
    memset(p, 0, sizeof(*p));
    p->gn = gn;
    p->evfd = -1;
    p->stop = 0;
}

static void pump_start_with_evfd(struct pump_ctx *p, int gn, int evfd) {
    pump_start(p, gn);
    p->evfd = evfd;
    if (pthread_create(&p->th, NULL, pump_main, p) == 0) p->started = 1;
    else CHECK(0, "pump pthread_create failed");
}

static void pump_stop(struct pump_ctx *p) {
    __atomic_store_n(&p->stop, 1, __ATOMIC_RELAXED);
    if (p->started) { pthread_join(p->th, NULL); p->started = 0; }
}

/* build argv for main; optional extra option tokens */
static int run_dpl_main(int infd, int outfd, int global_nodes,
                        const char *nodes_csv, unsigned long q,
                        const char *tok1, const char *tok2) {
    char a1[32], a2[32], a3[32], a4[32];
    snprintf(a1, sizeof(a1), "%d", infd);
    snprintf(a2, sizeof(a2), "%d", outfd);
    snprintf(a3, sizeof(a3), "%d", global_nodes);
    snprintf(a4, sizeof(a4), "%lu", q);
    char *argv[12];
    int ac = 0;
    argv[ac++] = (char *)"dpl_accounting_test";
    argv[ac++] = a1;
    argv[ac++] = a2;
    argv[ac++] = a3;
    argv[ac++] = (char *)FR_DIST_MODE_NAME;
    argv[ac++] = (char *)nodes_csv;
    argv[ac++] = a4;
    if (tok1) argv[ac++] = (char *)tok1;
    if (tok2) argv[ac++] = (char *)tok2;
    argv[ac] = NULL;
    return ring_numa_ingest_distributed_pwrite_lazy_main(ac, argv);
}

static void set_report_path(const char *path) {
    setenv("FORKRUN_NUMA_INGEST_REPORT", path, 1);
}

static void check_sentinel(unsigned long long claims, unsigned long long offset,
                           const char *name) {
    struct ChunkMeta *m = &g_state->meta_ring[claims & META_RING_MASK];
    CHECK(m->raw_offset == offset,
          "%s: sentinel raw_offset=%llu expected=%llu", name,
          (unsigned long long)m->raw_offset, offset);
    CHECK(m->raw_length == 0,
          "%s: sentinel raw_length=%llu expected=0", name,
          (unsigned long long)m->raw_length);
    CHECK(m->major_id == claims,
          "%s: sentinel major_id=%llu expected=%llu", name,
          (unsigned long long)m->major_id, claims);
    CHECK(g_state->ingest_publish_idx == claims + 1,
          "%s: ingest_publish_idx=%llu expected=%llu", name,
          (unsigned long long)g_state->ingest_publish_idx, claims + 1);
    CHECK(g_state->ingest_eof_idx == claims + 1,
          "%s: ingest_eof_idx=%llu expected=%llu", name,
          (unsigned long long)g_state->ingest_eof_idx, claims + 1);
}

static void check_published_meta_sum(const char *name,
                                     unsigned long long claims,
                                     unsigned long long expected) {
    unsigned long long sum = 0;
    for (unsigned long long i = 0; i < claims; i++) {
        sum += g_state->meta_ring[i & META_RING_MASK].raw_length;
    }
    CHECK(sum == expected, "%s: meta published sum=%llu expected=%llu",
          name, sum, expected);
}

/* run a fresh regular-file success scenario */
static void run_fresh_case(const char *name,
                           const unsigned char *data, size_t len,
                           unsigned long q, int global_nodes,
                           const char *nodes_csv,
                           int executors,
                           const int *selected, int n_selected,
                           const char *extra_token) {
    struct test_env e;
    env_init(&e, global_nodes);
    char in_path[512], rep_path[512];
    int infd = make_temp_file(in_path, sizeof(in_path), "in");
    write_all(infd, data, len);
    lseek(infd, 0, SEEK_SET);
    int outfd = memfd_or_temp();
    int rep_fd = make_temp_file(rep_path, sizeof(rep_path), "rep");
    close(rep_fd);
    set_report_path(rep_path);

    int evfd_done = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    CHECK(evfd_done >= 0, "%s: eventfd failed", name);
    evfd_chunk_done = evfd_done;

    struct pump_ctx pump;
    pump_start_with_evfd(&pump, global_nodes, evfd_done);

    int rc = run_dpl_main(infd, outfd, global_nodes, nodes_csv, q,
                          extra_token, NULL);

    pump_stop(&pump);

    unsigned long long claims = len == 0 ? 0 :
        (unsigned long long)((len + (size_t)q - 1) / (size_t)q);
    CHECK(rc == EXECUTION_SUCCESS, "%s: rc=%d expected success", name, rc);

    char *json = read_text_file(rep_path);
    CHECK(json != NULL, "%s: report missing", name);
    if (json) {
        struct report_view r;
        CHECK(parse_report(json, &r) == 0, "%s: report parse failed", name);
        check_report_common(name, &r, executors, q, claims, len, len,
                            len, len, claims, 0, 0, 0);
        CHECK(r.total_write_failures == 0, "%s: write_failures=%llu", name,
              r.total_write_failures);
        CHECK(r.cancelled == 0 && r.failed == 0,
              "%s: cancelled=%llu failed=%llu", name, r.cancelled, r.failed);
        if (selected && n_selected > 0) {
            for (unsigned long long i = 0; i < claims; i++) {
                int t = (int)g_state->meta_ring[i & META_RING_MASK].target_node;
                int ok = 0;
                for (int k = 0; k < n_selected; k++) if (selected[k] == t) ok = 1;
                CHECK(ok, "%s: claim %llu target %d not selected", name, i, t);
                CHECK(g_state->meta_ring[i & META_RING_MASK].raw_offset == i * q,
                      "%s: claim %llu raw_offset=%llu expected=%llu", name, i,
                      (unsigned long long)g_state->meta_ring[i & META_RING_MASK].raw_offset,
                      i * q);
            }
        }
        free(json);
    }
    check_sentinel(claims, len, name);
    check_published_meta_sum(name, claims, len);

    unsigned char *out = NULL; size_t outlen = 0;
    CHECK(read_fd_all(outfd, &out, &outlen) == 0, "%s: read out failed", name);
    CHECK(outlen == len, "%s: outlen=%zu expected=%zu", name, outlen, len);
    if (out && outlen == len && len > 0)
        CHECK(memcmp(out, data, len) == 0, "%s: output bytes mismatch", name);
    free(out);

    close(infd); close(outfd); close(evfd_done); unlink(in_path); unlink(rep_path);
    env_fini(&e);
}

static void run_pipe_case(const char *name, const unsigned char *data,
                          size_t len, unsigned long q, int global_nodes,
                          int executors) {
    struct test_env e;
    env_init(&e, global_nodes);
    char rep_path[512];
    int rep_fd = make_temp_file(rep_path, sizeof(rep_path), "prep");
    close(rep_fd);
    set_report_path(rep_path);

    int p[2];
    CHECK(pipe(p) == 0, "%s: pipe failed", name);
    write_all(p[1], data, len);
    close(p[1]);
    int outfd = memfd_or_temp();

    int evfd_done = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    CHECK(evfd_done >= 0, "%s: eventfd failed", name);
    evfd_chunk_done = evfd_done;

    struct pump_ctx pump;
    pump_start_with_evfd(&pump, global_nodes, evfd_done);

    int rc = run_dpl_main(p[0], outfd, global_nodes, "0,1", q, NULL, NULL);

    pump_stop(&pump);

    unsigned long long claims = len == 0 ? 0 :
        (unsigned long long)((len + (size_t)q - 1) / (size_t)q);
    CHECK(rc == EXECUTION_SUCCESS, "%s: rc=%d expected success", name, rc);
    char *json = read_text_file(rep_path);
    CHECK(json != NULL, "%s: report missing", name);
    if (json) {
        struct report_view r;
        CHECK(parse_report(json, &r) == 0, "%s: report parse failed", name);
        check_report_common(name, &r, executors, q, claims, len, len,
                            len, len, claims, 0, 0, 0);
        free(json);
    }
    check_sentinel(claims, len, name);
    check_published_meta_sum(name, claims, len);
    unsigned char *out = NULL; size_t outlen = 0;
    CHECK(read_fd_all(outfd, &out, &outlen) == 0, "%s: read out failed", name);
    CHECK(outlen == len, "%s: outlen=%zu expected=%zu", name, outlen, len);
    if (out && outlen == len && len > 0)
        CHECK(memcmp(out, data, len) == 0, "%s: output bytes mismatch", name);
    free(out);
    close(p[0]); close(outfd); close(evfd_done); unlink(rep_path);
    env_fini(&e);
}

static void run_cutoff_case(const char *name,
                            const unsigned char *data, size_t len,
                            unsigned long q, int global_nodes,
                            const char *nodes_csv, int executors,
                            unsigned long long cutoff_major,
                            int expect_exact_node_sum) {
    struct test_env e;
    env_init(&e, global_nodes);
    (void)executors;
    char in_path[512], rep_path[512];
    int infd = make_temp_file(in_path, sizeof(in_path), "in");
    write_all(infd, data, len);
    lseek(infd, 0, SEEK_SET);
    int outfd = memfd_or_temp();
    int rep_fd = make_temp_file(rep_path, sizeof(rep_path), "rep");
    close(rep_fd);
    set_report_path(rep_path);

    /* limit signaled via cutoff_major; scanners remain unfinished so the
     * cutoff predicate uses the issued-claims arm. */
    e.ss[0].cfg_limit = 1;
    e.gs->limit_cutoff_major = cutoff_major;

    int evfd_done = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    CHECK(evfd_done >= 0, "%s: eventfd failed", name);
    evfd_chunk_done = evfd_done;

    struct pump_ctx pump;
    pump_start_with_evfd(&pump, global_nodes, evfd_done);

    int rc = run_dpl_main(infd, outfd, global_nodes, nodes_csv, q, NULL, NULL);

    pump_stop(&pump);

    unsigned long long cutoff_bytes = cutoff_major * (unsigned long long)q;
    CHECK(rc == EXECUTION_SUCCESS, "%s: rc=%d expected success", name, rc);

    /* Independently derive the published prefix from the production
     * metadata frontier: EOF index E means sentinel major E-1 and data
     * claims 0..E-2 published (small test counts, no ring wrap). */
    unsigned long long eof_idx = g_state->ingest_eof_idx;
    CHECK(eof_idx != ~(uint64_t)0 && eof_idx >= 1,
          "%s: EOF sentinel not published (eof_idx=%llu)", name, eof_idx);
    unsigned long long published_claims = eof_idx ? eof_idx - 1 : 0;
    unsigned long long published_bytes = 0;
    for (unsigned long long i = 0; i < published_claims; i++)
        published_bytes += g_state->meta_ring[i & META_RING_MASK].raw_length;
    CHECK(published_claims > 0 && published_claims <= cutoff_major,
          "%s: published claims %llu not in (0,%llu]", name,
          published_claims, cutoff_major);
    CHECK(published_bytes == published_claims * (unsigned long long)q,
          "%s: published bytes %llu inconsistent with %llu full chunks",
          name, published_bytes, published_claims);
    if (expect_exact_node_sum) {
        CHECK(published_claims == cutoff_major,
              "%s: deterministic cutoff published %llu expected %llu",
              name, published_claims, cutoff_major);
        CHECK(published_bytes == cutoff_bytes,
              "%s: deterministic cutoff bytes %llu expected %llu",
              name, published_bytes, cutoff_bytes);
    }

    char *json = read_text_file(rep_path);
    CHECK(json != NULL, "%s: report missing", name);
    if (json) {
        struct report_view r;
        CHECK(parse_report(json, &r) == 0, "%s: report parse failed", name);
        CHECK(r.total_claims == published_claims,
              "%s: total_claims=%llu expected=%llu", name,
              r.total_claims, published_claims);
        CHECK(r.total_acquired == published_bytes,
              "%s: total_acquired=%llu expected=%llu", name,
              r.total_acquired, published_bytes);
        CHECK(r.total_materialized == published_bytes,
              "%s: total_materialized=%llu expected=%llu", name,
              r.total_materialized, published_bytes);
        CHECK(r.total_write_failures == 0 && r.cancelled == 0 && r.failed == 0,
              "%s: failures/cancel flags bad", name);
        CHECK(r.node_bytes_acquired == r.node_bytes_materialized,
              "%s: node acquired(%llu) != materialized(%llu)", name,
              r.node_bytes_acquired, r.node_bytes_materialized);
        if (expect_exact_node_sum) {
            CHECK(r.node_bytes_acquired == published_bytes,
                  "%s: node bytes=%llu expected=%llu", name,
                  r.node_bytes_acquired, published_bytes);
            CHECK(r.node_claims_acquired == published_claims,
                  "%s: node claims=%llu expected=%llu", name,
                  r.node_claims_acquired, published_claims);
        } else {
            /* A committed-but-unpublished claim past the cutoff may
             * remain in executor stats, but the join clamp must still
             * report exactly the published prefix; stats can never be
             * below that published prefix. */
            CHECK(r.node_bytes_acquired >= published_bytes,
                  "%s: node bytes=%llu < published prefix %llu", name,
                  r.node_bytes_acquired, published_bytes);
            CHECK(r.node_claims_acquired >= published_claims,
                  "%s: node claims=%llu < published prefix %llu", name,
                  r.node_claims_acquired, published_claims);
        }
        free(json);
    }
    check_sentinel(published_claims, published_bytes, name);
    check_published_meta_sum(name, published_claims, published_bytes);

    unsigned char *out = NULL; size_t outlen = 0;
    CHECK(read_fd_all(outfd, &out, &outlen) == 0, "%s: read out failed", name);
    CHECK(outlen >= published_bytes, "%s: outlen=%zu < prefix=%llu", name,
          outlen, published_bytes);
    if (out && outlen >= published_bytes && published_bytes > 0)
        CHECK(memcmp(out, data, (size_t)published_bytes) == 0,
              "%s: published prefix mismatch", name);
    free(out);

    close(infd); close(outfd); close(evfd_done); unlink(in_path); unlink(rep_path);
    env_fini(&e);
}

static void run_failure_case(const char *name, const unsigned char *data,
                             size_t len, unsigned long q, int global_nodes,
                             int executors) {
    struct test_env e;
    env_init(&e, global_nodes);
    (void)executors;
    char in_path[512], out_path[512], rep_path[512];
    int infd = make_temp_file(in_path, sizeof(in_path), "in");
    write_all(infd, data, len);
    lseek(infd, 0, SEEK_SET);
    int badfd = make_temp_file(out_path, sizeof(out_path), "ro");
    close(badfd);
    int outfd = open(out_path, O_RDONLY);   /* pwrite fails EBADF */
    CHECK(outfd >= 0, "%s: open ro out failed", name);
    int rep_fd = make_temp_file(rep_path, sizeof(rep_path), "rep");
    close(rep_fd);
    set_report_path(rep_path);

    int evfd_done = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    evfd_chunk_done = evfd_done;
    struct pump_ctx pump;
    pump_start_with_evfd(&pump, global_nodes, evfd_done);

    int rc = run_dpl_main(infd, outfd, global_nodes, "0", q, NULL, NULL);

    pump_stop(&pump);

    CHECK(rc == EXECUTION_FAILURE, "%s: rc=%d expected failure", name, rc);
    char *json = read_text_file(rep_path);
    CHECK(json != NULL, "%s: report missing on failure", name);
    if (json) {
        struct report_view r;
        CHECK(parse_report(json, &r) == 0, "%s: report parse failed", name);
        unsigned long long expected_acq = data[0] ? (unsigned long long)q : 0;
        CHECK(r.total_claims == 1, "%s: total_claims=%llu expected=1", name,
              r.total_claims);
        CHECK(r.total_acquired == expected_acq,
              "%s: total_acquired=%llu expected=%llu", name,
              r.total_acquired, expected_acq);
        CHECK(r.total_materialized == 0,
              "%s: total_materialized=%llu expected=0", name,
              r.total_materialized);
        CHECK(r.total_write_failures == 1,
              "%s: total_write_failures=%llu expected=1", name,
              r.total_write_failures);
        CHECK(r.failed == 1, "%s: failed=%llu expected=1", name, r.failed);
        CHECK(r.node_bytes_acquired == expected_acq,
              "%s: node acquired=%llu expected=%llu", name,
              r.node_bytes_acquired, expected_acq);
        CHECK(r.node_bytes_materialized == 0,
              "%s: node materialized=%llu expected=0", name,
              r.node_bytes_materialized);
        CHECK(r.node_claims_acquired == 1,
              "%s: node claims=%llu expected=1", name, r.node_claims_acquired);
        CHECK(r.total_acquired != r.total_materialized,
              "%s: acquired/materialized mismatch not observed", name);
        free(json);
    }
    CHECK(g_state->ingest_eof_idx == ~(uint64_t)0,
          "%s: EOF sentinel published on failure", name);
    CHECK(g_state->ingest_publish_idx == 0,
          "%s: data published on failure (%llu)", name,
          (unsigned long long)g_state->ingest_publish_idx);

    close(infd); close(outfd); close(evfd_done);
    unlink(in_path); unlink(out_path); unlink(rep_path);
    env_fini(&e);
}

struct cancel_watch {
    int evfd_eof;
    int started;
};

static void *cancel_watch_main(void *arg) {
    struct cancel_watch *w = (struct cancel_watch *)arg;
    for (int i = 0; i < 5000; i++) {
        if (__atomic_load_n(&g_state->dpl_launch_token, __ATOMIC_ACQUIRE) == 1) break;
        struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    /* let the executors enter their input poll/read wait */
    struct timespec ts = {0, 50000000}; nanosleep(&ts, NULL);
    if (state) __atomic_store_n(&state[0].emergency_abort, 1, __ATOMIC_SEQ_CST);
    if (w->evfd_eof >= 0) {
        uint64_t blast = 999999;
        ssize_t r = write(w->evfd_eof, &blast, sizeof(blast));
        (void)r;
    }
    return NULL;
}

static void run_cancel_case(const char *name) {
    struct test_env e;
    env_init(&e, 2);
    char rep_path[512];
    int rep_fd = make_temp_file(rep_path, sizeof(rep_path), "crep");
    close(rep_fd);
    set_report_path(rep_path);

    int p[2];
    CHECK(pipe(p) == 0, "%s: pipe failed", name);
    /* writer stays open: no data, no EOF */
    int outfd = memfd_or_temp();
    int evfd_eof = eventfd(0, EFD_NONBLOCK);
    CHECK(evfd_eof >= 0, "%s: eventfd failed", name);
    evfd_ingest_eof = evfd_eof;
    evfd_chunk_done = -1;

    struct cancel_watch w = { evfd_eof, 1 };
    pthread_t wt;
    CHECK(pthread_create(&wt, NULL, cancel_watch_main, &w) == 0,
          "%s: watcher create failed", name);

    int rc = run_dpl_main(p[0], outfd, 2, "0,1", 16, NULL, NULL);

    pthread_join(wt, NULL);
    CHECK(rc == EXECUTION_FAILURE, "%s: rc=%d expected failure", name, rc);
    char *json = read_text_file(rep_path);
    CHECK(json != NULL, "%s: report missing", name);
    if (json) {
        struct report_view r;
        CHECK(parse_report(json, &r) == 0, "%s: report parse failed", name);
        CHECK(r.total_claims == 0 && r.total_acquired == 0 &&
              r.total_materialized == 0,
              "%s: cancel totals %llu/%llu/%llu expected 0", name,
              r.total_claims, r.total_acquired, r.total_materialized);
        CHECK(r.node_bytes_acquired == 0 && r.node_bytes_materialized == 0 &&
              r.node_claims_acquired == 0,
              "%s: cancel node stats nonzero", name);
        free(json);
    }
    CHECK(g_state->ingest_eof_idx == ~(uint64_t)0,
          "%s: EOF sentinel published on cancel", name);
    CHECK(g_state->ingest_publish_idx == 0,
          "%s: data published on cancel", name);

    close(p[0]); close(p[1]); close(outfd); close(evfd_eof);
    unlink(rep_path);
    env_fini(&e);
}

static void make_identity(const char *path, char *out, size_t cap) {
    struct stat st;
    CHECK(stat(path, &st) == 0, "stat(%s): %s", path, strerror(errno));
    snprintf(out, cap, "%llu:%llu:%llu:%llu:%llu:%llu:%llu:0",
             (unsigned long long)st.st_dev,
             (unsigned long long)st.st_ino,
             (unsigned long long)st.st_size,
             (unsigned long long)st.st_mtim.tv_sec,
             (unsigned long long)st.st_mtim.tv_nsec,
             (unsigned long long)st.st_ctim.tv_sec,
             (unsigned long long)st.st_ctim.tv_nsec);
}

static void fill_launch_attestation(struct test_env *e, unsigned long q,
                                    int global_nodes, int selected_mask) {
    e->gs->dpl_launch_token = 1;
    e->gs->dpl_launch_src_base = 0;
    e->gs->dpl_launch_mode_code = 1;   /* aware */
    e->gs->dpl_launch_zero_copy = 0;
    e->gs->dpl_launch_q = q;
    e->gs->dpl_launch_global_nodes = (uint64_t)global_nodes;
    e->gs->dpl_launch_selected_mask[0] = (uint64_t)selected_mask;
}

static void seed_gen1_claim(struct test_env *e, unsigned long major,
                            unsigned long off, unsigned long len,
                            int target_node) {
    struct ChunkMeta *m = &e->gs->meta_ring[major & META_RING_MASK];
    m->raw_offset = off;
    m->raw_length = len;
    m->target_node = (uint32_t)target_node;
    m->major_id = major;
    uint64_t h = __atomic_load_n(&e->ss[target_node].chunk_queue_head, __ATOMIC_RELAXED);
    e->ss[target_node].chunk_queue[h & META_RING_MASK] = major;
    __atomic_store_n(&e->ss[target_node].chunk_queue_head, h + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&e->ss[target_node].chunk_queue_tail, h + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&e->ss[target_node].chunk_ready_head, h + 1, __ATOMIC_RELEASE);
}

static void run_attach_continue_case(const char *name,
                                     const unsigned char *data, size_t len,
                                     unsigned long q, int global_nodes,
                                     unsigned long inherited_P,
                                     unsigned long inherited_B) {
    struct test_env e;
    env_init(&e, global_nodes);
    char in_path[512], rep_path[512];
    int infd = make_temp_file(in_path, sizeof(in_path), "att");
    write_all(infd, data, len);
    lseek(infd, 0, SEEK_SET);
    int outfd = memfd_or_temp();
    int rep_fd = make_temp_file(rep_path, sizeof(rep_path), "rep");
    close(rep_fd);
    set_report_path(rep_path);

    /* Seed generator-1 frontier: P full claims on node 0 originating at 0. */
    CHECK(inherited_B == inherited_P * q, "%s: bad test baseline", name);
    fill_launch_attestation(&e, q, global_nodes, 0x3);
    for (unsigned long i = 0; i < inherited_P; i++) {
        seed_gen1_claim(&e, i, i * q, q, 0);
    }
    e.gs->ingest_publish_idx = inherited_P;
    e.gs->ingest_eof_idx = ~(uint64_t)0;

    /* Preserve prefix bytes in the shared memfd to verify gen-2 writes
     * start at claim_origin (not 0). */
    unsigned char *prefix = malloc((size_t)inherited_B + 1);
    for (unsigned long i = 0; i < inherited_B; i++) prefix[i] = (unsigned char)(0xA5 ^ (i & 0x3f));
    CHECK(pwrite(outfd, prefix, (size_t)inherited_B, 0) == (ssize_t)inherited_B,
          "%s: seed out prefix failed", name);
    free(prefix);

    char identity[256];
    make_identity(in_path, identity, sizeof(identity));
    int evfd_done = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    CHECK(evfd_done >= 0, "%s: eventfd failed", name);
    evfd_chunk_done = evfd_done;

    struct pump_ctx pump;
    pump_start_with_evfd(&pump, global_nodes, evfd_done);

    int rc = run_dpl_main(infd, outfd, global_nodes, "0,1", q,
                          "attach-v1", identity);

    pump_stop(&pump);

    unsigned long long total_claims =
        (unsigned long long)((len + (size_t)q - 1) / (size_t)q);
    unsigned long long delta_bytes = (unsigned long long)len - inherited_B;
    unsigned long long delta_claims = total_claims - inherited_P;
    CHECK(rc == EXECUTION_SUCCESS, "%s: rc=%d expected success", name, rc);

    char *json = read_text_file(rep_path);
    CHECK(json != NULL, "%s: report missing", name);
    if (json) {
        struct report_view r;
        CHECK(parse_report(json, &r) == 0, "%s: report parse failed", name);
        check_report_common(name, &r, 2, q, total_claims, len, len,
                            delta_bytes, delta_bytes, delta_claims,
                            1, inherited_P, inherited_B);
        CHECK(r.total_write_failures == 0 && r.cancelled == 0 && r.failed == 0,
              "%s: flags bad", name);
        free(json);
    }
    check_sentinel(total_claims, len, name);
    check_published_meta_sum(name, total_claims, len);

    /* Published metadata must stay contiguous from the inherited prefix. */
    for (unsigned long long i = 0; i < total_claims; i++) {
        struct ChunkMeta *m = &e.gs->meta_ring[i & META_RING_MASK];
        CHECK(m->major_id == i && m->raw_offset == i * q,
              "%s: claim %llu meta major=%llu off=%llu", name, i,
              (unsigned long long)m->major_id, (unsigned long long)m->raw_offset);
    }

    unsigned char *out = NULL; size_t outlen = 0;
    CHECK(read_fd_all(outfd, &out, &outlen) == 0, "%s: read out failed", name);
    CHECK(outlen == len, "%s: outlen=%zu expected=%zu", name, outlen, len);
    if (out && outlen == len) {
        int prefix_ok = 1;
        for (unsigned long i = 0; i < inherited_B; i++)
            if (out[i] != (unsigned char)(0xA5 ^ (i & 0x3f))) prefix_ok = 0;
        CHECK(prefix_ok, "%s: inherited prefix overwritten", name);
        CHECK(memcmp(out + inherited_B, data + inherited_B,
                     (size_t)(len - inherited_B)) == 0,
              "%s: gen2 bytes mismatch", name);
    }
    free(out);

    close(infd); close(outfd); close(evfd_done);
    unlink(in_path); unlink(rep_path);
    env_fini(&e);
}

static void run_attach_sentinel_finisher_case(const char *name,
                                              const unsigned char *data,
                                              size_t len, unsigned long q,
                                              int global_nodes) {
    struct test_env e;
    env_init(&e, global_nodes);
    char in_path[512], rep_path[512];
    int infd = make_temp_file(in_path, sizeof(in_path), "atts");
    write_all(infd, data, len);
    lseek(infd, 0, SEEK_SET);
    int outfd = memfd_or_temp();
    int rep_fd = make_temp_file(rep_path, sizeof(rep_path), "rep");
    close(rep_fd);
    set_report_path(rep_path);

    /* gen1: claim 0 full Q, claim 1 partial remainder reaching EOF; then a
     * published EOF sentinel at major 2.  Frontier P=2 data claims, B=len. */
    unsigned long q0 = q;
    unsigned long q1 = (unsigned long)len - q;
    CHECK(len > q && q1 < q && q1 > 0, "%s: bad test sizes", name);
    fill_launch_attestation(&e, q, global_nodes, 0x3);
    seed_gen1_claim(&e, 0, 0, q0, 0);
    seed_gen1_claim(&e, 1, q0, q1, 0);
    /* sentinel major 2 */
    struct ChunkMeta *sm = &e.gs->meta_ring[2 & META_RING_MASK];
    sm->raw_offset = len;
    sm->raw_length = 0;
    sm->major_id = 2;
    sm->target_node = 0;
    uint64_t h = __atomic_load_n(&e.ss[0].chunk_queue_head, __ATOMIC_RELAXED);
    e.ss[0].chunk_queue[h & META_RING_MASK] = 2;
    __atomic_store_n(&e.ss[0].chunk_queue_head, h + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&e.ss[0].chunk_queue_tail, h + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&e.ss[0].chunk_ready_head, h + 1, __ATOMIC_RELEASE);
    e.gs->ingest_publish_idx = 3;
    e.gs->ingest_eof_idx = ~(uint64_t)0;   /* unposted: finisher must post H */

    char identity[256];
    make_identity(in_path, identity, sizeof(identity));

    int rc = run_dpl_main(infd, outfd, global_nodes, "0,1", q,
                          "attach-v1", identity);

    CHECK(rc == EXECUTION_SUCCESS, "%s: rc=%d expected success", name, rc);
    char *json = read_text_file(rep_path);
    CHECK(json != NULL, "%s: report missing", name);
    if (json) {
        struct report_view r;
        CHECK(parse_report(json, &r) == 0, "%s: report parse failed", name);
        check_report_common(name, &r, 2, q, 2, len, len,
                            0, 0, 0, 1, 2, len);
        CHECK(r.total_write_failures == 0 && r.cancelled == 0 && r.failed == 0,
              "%s: flags bad", name);
        free(json);
    }
    CHECK(e.gs->ingest_eof_idx == 3,
          "%s: finisher did not post EOF index 3 (got %llu)", name,
          (unsigned long long)e.gs->ingest_eof_idx);
    CHECK(e.gs->ingest_publish_idx == 3,
          "%s: publish idx changed on finisher (%llu)", name,
          (unsigned long long)e.gs->ingest_publish_idx);

    close(infd); close(outfd);
    unlink(in_path); unlink(rep_path);
    env_fini(&e);
}

int main(void) {
    signal(SIGALRM, timeout_handler);
    alarm(60);

    /* Build deterministic corpus. */
    const size_t max_len = 65536;
    unsigned char *big = malloc(max_len);
    CHECK(big != NULL, "malloc corpus");
    if (!big) return 1;
    for (size_t i = 0; i < max_len; i++)
        big[i] = (unsigned char)((i * 131 + 17) & 0xff);

    /* 1. empty regular file */
    run_fresh_case("empty", big, 0, 4, 2, "0,1", 2, NULL, 0, NULL);

    /* 2. single chunk */
    run_fresh_case("single-chunk", big, 8, 8, 1, "0", 1, NULL, 0, NULL);

    /* 3. partial final chunk */
    {
        int sel[4] = {0, 1, 2, 3};
        run_fresh_case("partial-final", big, 35, 16, 4, "0,1,2,3", 4,
                       sel, 4, NULL);
    }

    /* 4. multi-chunk / multi-executor */
    {
        int sel[4] = {0, 1, 2, 3};
        run_fresh_case("multi-chunk", big, 1000, 32, 4, "0,1,2,3", 4,
                       sel, 4, NULL);
    }

    /* 5. multiple logical shards (non-contiguous selected subset) */
    {
        int sel[4] = {0, 2, 5, 7};
        run_fresh_case("multi-shard", big, 555, 24, 8, "0,2,5,7", 4,
                       sel, 4, NULL);
    }

    /* 6. high executor/shard concurrency */
    {
        char csv[256]; int pos = 0;
        int sel[16];
        for (int i = 0; i < 16; i++) {
            sel[i] = i;
            pos += snprintf(csv + pos, sizeof(csv) - (size_t)pos,
                            "%s%d", i ? "," : "", i);
        }
        run_fresh_case("high-concurrency-16", big, 65536, 256, 16, csv, 16,
                       sel, 16, NULL);
    }

    /* 7. zero-copy pread-only transfer path */
    {
        int sel[4] = {0, 1, 2, 3};
        run_fresh_case("pread-only", big, 1000, 64, 4, "0,1,2,3", 4,
                       sel, 4, "pread-v1");
    }

    /* 8. unknown-size pipe input (window mode) */
    run_pipe_case("pipe-unknown", big, 1000, 32, 2, 2);

    /* 9. cutoff/limit reconciliation: deterministic single executor */
    run_cutoff_case("cutoff-single", big, 40, 4, 2, "0", 1, 5, 1);
    /* 10. cutoff with multiple executors: clamp to published prefix */
    run_cutoff_case("cutoff-multi", big, 40, 4, 4, "0,1,2,3", 4, 5, 0);

    /* 11. executor failure after acquisition before materialization */
    run_failure_case("pwrite-failure", big, 40, 4, 1, 1);

    /* 12. cancellation while blocked on empty pipe */
    run_cancel_case("external-cancel");

    /* 13. attach/restart with nonzero inherited byte offset */
    run_attach_continue_case("attach-continue", big, 20, 4, 2, 2, 8);
    /* 14. attach finisher on already-sentinel frontier (baseline only) */
    run_attach_sentinel_finisher_case("attach-sentinel-finisher",
                                      big, 6, 4, 2);

    free(big);
    alarm(0);
    if (fails == 0) {
        printf("ALL DPL PER-EXECUTOR ACCOUNTING CHECKS PASSED\n");
        return 0;
    }
    fprintf(stderr, "%d FAILURES\n", fails);
    return 1;
}
