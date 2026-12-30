/* test_dpl_known_size_faa_core.c — focused DPL known-size FAA proof harness.
 *
 * Compiles distributed_pwrite_lazy.c into a standalone executable with the
 * existing test-only setup seam (-DFR_DIST_TEST_STUB_SETUP; no NUMA syscalls)
 * and checks:
 *   - capacity computation (known-size matrix + overflow/calloc guards)
 *   - allocator mode selection (known-size regular always needs FAA; unknown
 *     streams keep bounded CAS/window reuse)
 *   - known-size FAA: unique tickets, capacity guard, per-executor terminal
 *     ticket bound, metadata bounds/lifetime over full executor runs
 *   - attach/restart with nonzero inherited claim_base/claim_origin
 *   - impossible-ticket guard: explicit internal failure, never EOF
 *
 * Build (example):
 *   gcc -O1 -g -Wall -Wextra -pthread -DFR_DIST_TEST_STUB_SETUP \
 *       test_dpl_known_size_faa_core.c -o /tmp/test_dpl_known_size_faa_core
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
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

/* production-name stubs for standalone link; production pulls these from
 * forkrun_ring.c / _shim.c (test-only). */
#define EXECUTION_FAILURE 1
#define EXECUTION_SUCCESS 0
#define META_RING_SIZE 4096
#define META_RING_MASK (META_RING_SIZE - 1)
#define FR_MINOR_MASK ((1ULL << 22) - 1ULL)
#define FR_MAX_LOGICAL_NODES 512
#define atomic_load_relaxed(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define atomic_store_relaxed(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define atomic_store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define atomic_load_acquire(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)

struct ChunkMeta {
    uint64_t raw_offset, raw_length;
    uint32_t target_node;
    uint64_t major_id;
    uint64_t actual_end, cum_lines;
};
struct SharedState {
    uint64_t chunk_queue_head;
    uint64_t chunk_ready_head;
    uint64_t chunk_queue_tail;
    uint64_t chunk_queue[META_RING_SIZE];
    uint64_t indexer_major;
    uint64_t scan_claim_major;
    uint32_t indexer_waiters;
    uint64_t stats_chunks_assigned;
    uint8_t emergency_abort;
    uint8_t scanner_finished;
    uint64_t cfg_limit;
    uint32_t chunk_buffer_limit;
    uint64_t cfg_batch_start;
    uint8_t mode_byte;
};
struct GlobalState {
    struct ChunkMeta meta_ring[META_RING_SIZE];
    uint64_t ingest_publish_idx;
    uint64_t ingest_eof_idx;
    uint64_t limit_cutoff_major;
    int emergency_abort;
    int abort_reason;
    uint64_t dpl_launch_token, dpl_launch_infd, dpl_launch_outfd;
    uint64_t dpl_launch_global_nodes, dpl_launch_q, dpl_launch_mode_code;
    uint64_t dpl_launch_zero_copy, dpl_launch_src_base, dpl_launch_degraded;
    uint64_t dpl_launch_selected_mask[8];
};
struct SharedState *state;
struct GlobalState *g_state;
int *evfd_indexer_arr;
int evfd_ingest_eof = -1;
int evfd_chunk_done = -1;
int evfd_ingest_data = -1;
int allocated_num_nodes = 4;
uint32_t *g_logical_to_phys_map;
uint8_t g_numa_blind = 0;

void pull_fire_alarm_reason(uint8_t r) {
    (void)r;
    if (g_state) __atomic_store_n(&g_state->emergency_abort, 1, __ATOMIC_SEQ_CST);
    if (state) __atomic_store_n(&state[0].emergency_abort, 1, __ATOMIC_SEQ_CST);
}
long sys_write(int fd, const void *b, unsigned long n) {
    ssize_t w = write(fd, b, (size_t)n);
    return (long)(w < 0 ? -1 : w);
}
long sys_read(int fd, void *b, unsigned long n) {
    ssize_t r = read(fd, b, (size_t)n);
    return (long)(r < 0 ? -1 : r);
}
const char *get_string_value(const char *s) { (void)s; return 0; }
int pin_to_numa_node(int n) { (void)n; return 0; }

#include "distributed_pwrite_lazy.c"

static int fails = 0;
#define CHECK(c, msg) do { \
    if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, msg); fails++; } \
} while (0)

static int memfd_new(void) {
    int fd = (int)syscall(SYS_memfd_create, "dpl_faa_test", 0);
    if (fd < 0) fd = mkstemp("/tmp/dpl_faa_test_XXXXXX");
    return fd;
}

static void write_all(int fd, const char *path, const unsigned char *data,
                      unsigned long len) {
    int out = (fd >= 0) ? fd : open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (out < 0) return;
    unsigned long off = 0;
    while (off < len) {
        ssize_t n = write(out, data + off, (size_t)(len - off));
        if (n <= 0) break;
        off += (unsigned long)n;
    }
    if (fd < 0) close(out);
}

struct fr_dist_node_stat *g_stats;

struct run_cfg { struct fr_dist_ctx *c; int node; struct fr_dist_node_stat *st; };
static void *run_exec(void *a) {
    struct run_cfg *r = (struct run_cfg *)a;
    struct fr_dist_worker w = { r->c, r->node, r->st };
    return fr_dist_executor(&w);
}

static int ctx_mutexes_init(struct fr_dist_ctx *c) {
    if (pthread_mutex_init(&c->mu, NULL) != 0) return -1;
    if (pthread_mutex_init(&c->splice_mu, NULL) != 0) return -1;
    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) != 0) return -1;
    if (pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) != 0 ||
        pthread_cond_init(&c->cv_input, &ca) != 0 ||
        pthread_cond_init(&c->cv_publish, &ca) != 0 ||
        pthread_cond_init(&c->cv_done, &ca) != 0) {
        pthread_condattr_destroy(&ca);
        return -1;
    }
    pthread_condattr_destroy(&ca);
    return 0;
}

static void ctx_mutexes_destroy(struct fr_dist_ctx *c) {
    pthread_cond_destroy(&c->cv_input);
    pthread_cond_destroy(&c->cv_publish);
    pthread_cond_destroy(&c->cv_done);
    pthread_mutex_destroy(&c->mu);
    pthread_mutex_destroy(&c->splice_mu);
}

/* Allocate claim arrays and initialize a known-size regular ctx. */
static int known_ctx_init(struct fr_dist_ctx *c, int infd, int outfd,
                          int execs, int global_nodes, unsigned long Q,
                          unsigned long total, unsigned long capacity,
                          unsigned long base, unsigned long origin,
                          unsigned long next_ticket) {
    memset(c, 0, sizeof(*c));
    c->infd = infd; c->outfd = outfd;
    c->num_nodes = execs; c->global_num_nodes = global_nodes;
    c->Q = Q; c->total_known = total;
    c->src_is_regular = 1; c->claim_window = 0;
    c->capacity = capacity;
    c->wake_r = -1; c->wake_w = -1;
    c->last_target = -1;
    c->eof_claim = ~0ul;
    c->claim_base = base; c->claim_origin = origin;
    c->next_claim = next_ticket; c->input_turn = next_ticket;
    c->next_publish = next_ticket; c->total_claims = next_ticket;
    c->published_count = next_ticket;
    unsigned long B = origin + (next_ticket - base) * Q;
    c->total_acquired = B; c->total_materialized = B; c->published_bytes = B;
    if (ctx_mutexes_init(c) != 0) return -1;
    c->claim_done = calloc(capacity, sizeof(int));
    c->claim_off = calloc(capacity, sizeof(unsigned long));
    c->claim_len = calloc(capacity, sizeof(unsigned long));
    c->claim_node = calloc(capacity, sizeof(int));
    if (!c->claim_done || !c->claim_off || !c->claim_len || !c->claim_node)
        return -1;
    return 0;
}

static void ctx_arrays_free(struct fr_dist_ctx *c) {
    free(c->claim_done); free(c->claim_off);
    free(c->claim_len); free(c->claim_node);
    ctx_mutexes_destroy(c);
}

static void reset_globals(int nodes) {
    static struct SharedState st[64];
    static struct GlobalState gs;
    static int ev[64];
    memset(st, 0, sizeof(st)); memset(&gs, 0, sizeof(gs));
    /* No consumer in this harness: admit all claims by disabling the
     * queue-depth backpressure predicate (still exercises every publish
     * path); the F-NUMA1 window remains satisfied for these small runs. */
    for (int i = 0; i < 64; i++) { ev[i] = -1; st[i].chunk_buffer_limit = 1u << 20; }
    state = st; g_state = &gs; evfd_indexer_arr = ev;
    evfd_ingest_eof = -1; evfd_chunk_done = -1;
    allocated_num_nodes = (uint32_t)nodes;
}

/* Full executor run over a real regular file; verifies exact coverage,
 * metadata bounds, final publication and terminal ticket bound. */
static void run_known_executors(unsigned long total, unsigned long Q,
                                int execs, int nodes,
                                unsigned long attach_P,
                                unsigned long attach_B,
                                int partial_expected) {
    unsigned char *data = malloc(total ? total : 1);
    if (!data) { CHECK(0, "malloc data"); return; }
    for (unsigned long k = 0; k < total; k++)
        data[k] = (unsigned char)('A' + (int)((k * 131ul) % 251ul));
    char path[] = "/tmp/dpl_faa_file_XXXXXX";
    int ffd = mkstemp(path);
    CHECK(ffd >= 0, "mkstemp");
    if (ffd < 0) { free(data); return; }
    write_all(ffd, path, data, total);
    unsigned long capacity = 0;
    CHECK(fr_dist_capacity_compute(total, Q, execs, &capacity),
          "capacity compute known");
    CHECK(capacity >= (total + Q - 1) / Q + (unsigned long)execs,
          "capacity covers claims+executors");

    int outfd = memfd_new();
    CHECK(outfd >= 0, "memfd");
    if (attach_B > 0) {
        unsigned long off = 0;
        while (off < attach_B) {
            ssize_t n = pwrite(outfd, data + off, (size_t)(attach_B - off), (off_t)off);
            if (n <= 0) break;
            off += (unsigned long)n;
        }
    }
    CHECK(lseek(ffd, (off_t)attach_B, SEEK_SET) >= 0, "seek start offset");

    reset_globals(nodes);
    struct fr_dist_ctx c;
    CHECK(known_ctx_init(&c, ffd, outfd, execs, nodes, Q, total,
                         capacity, attach_P, attach_B, attach_P) == 0,
          "ctx init");
    c.published_bytes = attach_B;
    c.published_count = attach_P;
    c.total_claims = attach_P;
    c.next_publish = attach_P;
    /* pre-populate prior attach slots with a distinct sentinel to prove
     * the new generation never rewrites them */
    for (unsigned long i = 0; i < attach_P && i < capacity; i++) {
        c.claim_off[i] = 0x11111111ul + i;
        c.claim_len[i] = 0x22222222ul + i;
        c.claim_node[i] = 77;
        c.claim_done[i] = 0;
    }
    /* mark all unallocated slots */
    for (unsigned long i = attach_P; i < capacity; i++) {
        c.claim_off[i] = 0xAAAA0000ul + i;
        c.claim_len[i] = 0xBBBB0000ul + i;
        c.claim_node[i] = 0x5A5A;
        c.claim_done[i] = 0;
    }

    pthread_t th[64];
    struct run_cfg rc[64];
    struct fr_dist_node_stat stats[64];
    memset(stats, 0, sizeof(stats));
    CHECK(execs <= 64, "execs<=64");
    for (int k = 0; k < execs; k++) {
        rc[k].c = &c; rc[k].node = k % nodes; rc[k].st = &stats[k];
        int rc_p = pthread_create(&th[k], NULL, run_exec, &rc[k]);
        CHECK(rc_p == 0, "pthread_create");
        if (rc_p != 0) { execs = k; break; }
    }
    for (int k = 0; k < execs; k++) pthread_join(th[k], NULL);
    pthread_mutex_lock(&c.mu);
    fr_dist_publish_locked(&c, c.num_nodes);
    pthread_mutex_unlock(&c.mu);

    unsigned long C = (total + Q - 1) / Q;
    unsigned long expected_final_next = C + (unsigned long)execs;
    CHECK(!c.failed && !c.cancelled, "not failed/cancelled");
    CHECK(c.total_claims == C, "total_claims == ceil(total/Q)");
    CHECK(c.next_publish == C && c.published_count == C,
          "publication frontier == claims");
    CHECK(c.total_acquired == total && c.total_materialized == total,
          "byte totals");
    if (partial_expected) {
        CHECK(c.next_claim >= C && c.next_claim <= expected_final_next,
              "partial terminal ticket bound");
    } else {
        CHECK(c.next_claim == expected_final_next,
              "exact-chunk terminal tickets == one per executor");
    }
    CHECK(c.next_claim <= capacity, "next_claim <= capacity");

    unsigned long off = 0, sum = 0;
    for (unsigned long i = 0; i < C; i++) {
        if (i < attach_P) {
            CHECK(c.claim_off[i] == 0x11111111ul + i &&
                  c.claim_len[i] == 0x22222222ul + i &&
                  c.claim_node[i] == 77 && c.claim_done[i] == 0,
                  "attach prior slot untouched");
            off += Q; /* prior full chunks (B == P*Q in this test) */
            continue;
        }
        unsigned long want_len = (off + Q <= total) ? Q : (total - off);
        CHECK(c.claim_off[i] == off, "claim offset contiguous");
        CHECK(c.claim_len[i] == want_len, "claim length exact");
        CHECK(c.claim_done[i] == 1, "data claim done");
        CHECK(c.claim_node[i] >= 0 && c.claim_node[i] < nodes,
              "claim node valid");
        off += c.claim_len[i];
        sum += c.claim_len[i];
    }
    CHECK(off == total, "metadata covers total");
    CHECK(sum + attach_B == total, "new metadata byte sum");
    for (unsigned long i = C; i < capacity; i++) {
        CHECK(c.claim_off[i] == 0xAAAA0000ul + i &&
              c.claim_len[i] == 0xBBBB0000ul + i &&
              c.claim_node[i] == 0x5A5A && c.claim_done[i] == 0,
              "unused/terminal metadata slot untouched");
    }
    char *got = malloc(total ? total : 1);
    CHECK(got != NULL, "malloc got");
    if (got) {
        unsigned long gotn = 0;
        while (gotn < total) {
            ssize_t n = pread(outfd, got + gotn, (size_t)(total - gotn),
                              (off_t)gotn);
            if (n <= 0) break;
            gotn += (unsigned long)n;
        }
        CHECK(gotn == total && memcmp(got, data, total) == 0,
              "memfd bytes exact");
        free(got);
    }
    ctx_arrays_free(&c);
    close(outfd); close(ffd); unlink(path);
    free(data);
}

struct alloc_worker { struct fr_dist_ctx *c; unsigned long *tickets; long count; long cap; };

static void *alloc_thread(void *p) {
    struct alloc_worker *w = (struct alloc_worker *)p;
    while (w->count < w->cap) {
        unsigned long t = fr_dist_alloc_claim(w->c);
        if (t == FR_DIST_CLAIM_NONE) break;
        w->tickets[w->count++] = t;
    }
    return NULL;
}

int main(void) {
    unsetenv("FR_DIST_TEST_WINDOW");
    /* ---- capacity computation and overflow safety ---- */
    {
        unsigned long cap = 12345;
        CHECK(fr_dist_capacity_compute(~0ul, 2097152UL, 1, &cap) &&
              cap == FR_DIST_CLAIM_WINDOW, "unknown window capacity");
        CHECK(fr_dist_capacity_compute(0, 4096, 4, &cap) && cap == 16,
              "empty min capacity");
        CHECK(fr_dist_capacity_compute(1, 4096, 4, &cap) && cap == 16,
              "subchunk min capacity");
        CHECK(fr_dist_capacity_compute(4096, 4096, 4, &cap) && cap == 16,
              "one chunk min capacity");
        CHECK(fr_dist_capacity_compute(4096 * 9, 4096, 8, &cap) && cap == 21,
              "9 claims 8 executors capacity");
        CHECK(fr_dist_capacity_compute(4096 * 9 + 1, 4096, 8, &cap) && cap == 22,
              "partial claim capacity");
        CHECK(fr_dist_capacity_compute(100, 1, 3, &cap) && cap == 107,
              "Q=1 capacity");
        CHECK(!fr_dist_capacity_compute(100, 0, 1, &cap), "Q0 rejected");
        CHECK(!fr_dist_capacity_compute(100, 4096, -1, &cap),
              "negative executors rejected");
        CHECK(!fr_dist_capacity_compute(100, (unsigned long)INT64_MAX + 1ul,
                                        1, &cap), "oversize Q rejected");
        CHECK(!fr_dist_capacity_compute(ULONG_MAX - 1ul, 1, 1, &cap),
              "claims+slack overflow rejected");
        CHECK(!fr_dist_capacity_compute(ULONG_MAX - 5ul, 1, 1, &cap),
              "capacity calloc representability rejected");
        CHECK(!fr_dist_capacity_compute((unsigned long)INT64_MAX, 1, 1, &cap),
              "INT64_MAX capacity calloc rejected");
        /* total==~0ul is the unknown-size sentinel => window mode */
        CHECK(fr_dist_capacity_compute(ULONG_MAX, 3, 1, &cap) &&
              cap == FR_DIST_CLAIM_WINDOW, "ULONG_MAX sentinel is window");
    }

    /* ---- allocator selection predicate ---- */
    {
        struct fr_dist_ctx k; memset(&k, 0, sizeof(k));
        k.src_is_regular = 1; k.total_known = 100; k.claim_window = 0;
        CHECK(fr_dist_known_size_regular(&k), "known regular selects FAA");
        k.attach_mode = 1; k.claim_base = 2; k.claim_origin = 16;
        CHECK(fr_dist_known_size_regular(&k), "attach known regular selects FAA");
        struct fr_dist_ctx u; memset(&u, 0, sizeof(u));
        u.total_known = ~0ul; u.capacity = 8; u.claim_window = 8;
        CHECK(!fr_dist_known_size_regular(&u), "unknown stream does not select FAA");
        struct fr_dist_ctx u2; memset(&u2, 0, sizeof(u2));
        u2.src_is_regular = 1; u2.total_known = ~0ul; u2.claim_window = 0;
        CHECK(!fr_dist_known_size_regular(&u2), "missing known total rejected");
        struct fr_dist_ctx u3; memset(&u3, 0, sizeof(u3));
        u3.src_is_regular = 0; u3.total_known = 100; u3.claim_window = 0;
        CHECK(!fr_dist_known_size_regular(&u3), "non-regular rejected");
        struct fr_dist_ctx u4; memset(&u4, 0, sizeof(u4));
        u4.src_is_regular = 1; u4.total_known = 100; u4.claim_window = 8;
        CHECK(!fr_dist_known_size_regular(&u4), "window ctx rejected");
    }

    /* ---- known-size FAA single-thread capacity guard ---- */
    {
        struct fr_dist_ctx k; memset(&k, 0, sizeof(k));
        k.src_is_regular = 1; k.total_known = 1000; k.claim_window = 0;
        k.capacity = 8; k.next_claim = 0;
        for (unsigned long i = 0; i < 8; i++) {
            unsigned long t = fr_dist_alloc_claim(&k);
            CHECK(t == i, "known FAA sequential ticket");
        }
        CHECK(fr_dist_alloc_claim(&k) == FR_DIST_CLAIM_NONE,
              "known FAA out-of-capacity ticket rejected");
        CHECK(k.next_claim == 9, "FAA advanced once on rejected ticket");
        CHECK(fr_dist_alloc_claim(&k) == FR_DIST_CLAIM_NONE,
              "known FAA still rejects past capacity");
        CHECK(k.next_claim == 10, "FAA advanced again on rejected ticket");
        struct fr_dist_ctx n; memset(&n, 0, sizeof(n));
        n.src_is_regular = 1; n.total_known = 1000; n.claim_window = 0;
        n.capacity = 8; n.next_claim = ULONG_MAX;
        CHECK(fr_dist_alloc_claim(&n) == FR_DIST_CLAIM_NONE,
              "ULONG_MAX ticket rejected");
    }

    /* ---- unknown-size bounded CAS/window behavior preserved ---- */
    {
        struct fr_dist_ctx u; memset(&u, 0, sizeof(u));
        u.total_known = ~0ul; u.capacity = 8; u.claim_window = 8;
        u.next_publish_mirror = 0; u.next_claim = 0;
        CHECK(!fr_dist_known_size_regular(&u), "unknown path selected");
        for (unsigned long i = 0; i < 8; i++)
            CHECK(fr_dist_alloc_claim(&u) == i, "unknown CAS sequential ticket");
        CHECK(u.next_claim == 8, "unknown CAS counter at window edge");
        CHECK(fr_dist_alloc_claim(&u) == FR_DIST_CLAIM_NONE,
              "unknown window gate rejects unpublished slot");
        CHECK(u.next_claim == 8, "unknown CAS rejection does not increment");
        u.next_publish_mirror = 1;
        CHECK(fr_dist_alloc_claim(&u) == 8,
              "unknown window allows after mirror advance");
        CHECK(u.next_claim == 9, "unknown CAS advances on success");
        u.next_claim = ULONG_MAX; u.next_publish_mirror = ULONG_MAX - 8;
        CHECK(fr_dist_alloc_claim(&u) == FR_DIST_CLAIM_NONE,
              "unknown ULONG_MAX ticket rejected");
        CHECK(u.next_claim == ULONG_MAX, "unknown ULONG_MAX no wrap");
    }

    /* ---- high-concurrency FAA uniqueness/no loss (repeated) ---- */
    {
        const int NT = 32;
        const unsigned long CAP = 512;
        unsigned long *tickets = malloc((size_t)NT * CAP * sizeof(unsigned long));
        CHECK(tickets != NULL, "tickets alloc");
        unsetenv("FR_DIST_TEST_WINDOW");
        for (int rep = 0; rep < 25 && tickets; rep++) {
            struct fr_dist_ctx k; memset(&k, 0, sizeof(k));
            k.src_is_regular = 1; k.total_known = 100000; k.claim_window = 0;
            k.capacity = CAP; k.next_claim = 0;
            pthread_t th[NT];
            struct alloc_worker *wt = calloc(NT, sizeof(*wt));
            CHECK(wt != NULL, "workers alloc");
            long total_ok = 0;
            for (int i = 0; i < NT; i++) {
                wt[i].c = &k; wt[i].tickets = tickets + (size_t)i * CAP;
                wt[i].cap = (long)CAP; wt[i].count = 0;
                CHECK(pthread_create(&th[i], NULL, alloc_thread, &wt[i]) == 0,
                      "alloc thread");
            }
            for (int i = 0; i < NT; i++) pthread_join(th[i], NULL);
            for (int i = 0; i < NT; i++) total_ok += wt[i].count;
            CHECK(total_ok == (long)CAP, "all capacity tickets issued once");
            unsigned char seen[CAP];
            memset(seen, 0, sizeof(seen));
            int dup = 0, oob = 0;
            for (int i = 0; i < NT; i++) {
                for (long j = 0; j < wt[i].count; j++) {
                    unsigned long t = wt[i].tickets[j];
                    if (t >= CAP) { oob = 1; continue; }
                    if (seen[t]) dup = 1;
                    seen[t] = 1;
                }
            }
            CHECK(!dup && !oob, "no duplicate/OOB FAA tickets");
            for (unsigned long i = 0; i < CAP; i++)
                if (!seen[i]) { CHECK(0, "no missing FAA ticket"); break; }
            CHECK(k.next_claim <= CAP + NT, "bounded rejected FAA advances");
            free(wt);
        }
        free(tickets);
    }

    /* ---- full executor runs: exact/partial/overcommit/attach ---- */
    reset_globals(8);
    /* exact one chunk, 1 executor */
    run_known_executors(64, 16, 1, 4, 0, 0, 0);
    /* multiple exact chunks, 4 executors */
    run_known_executors(160, 16, 4, 4, 0, 0, 0);
    /* multiple chunks + partial final, 8 executors */
    run_known_executors(180, 16, 8, 8, 0, 0, 1);
    /* fewer chunks than executors */
    run_known_executors(16, 16, 8, 8, 0, 0, 0);
    /* executors >> chunks */
    run_known_executors(3, 16, 16, 16, 0, 0, 1);
    /* empty file */
    run_known_executors(0, 16, 8, 8, 0, 0, 0);
    /* attach/restart: nonzero inherited base/origin, exact multiple */
    run_known_executors(160, 16, 4, 4, 3, 48, 0);
    /* attach/restart with partial final (single remaining partial chunk) */
    run_known_executors(180, 16, 4, 4, 10, 160, 1);

    /* ---- impossible ticket: explicit failure, metadata untouched ---- */
    {
        reset_globals(2);
        char path[] = "/tmp/dpl_faa_guard_XXXXXX";
        int ffd = mkstemp(path);
        CHECK(ffd >= 0, "guard mkstemp");
        unsigned char buf[32];
        memset(buf, 'z', sizeof(buf));
        write_all(ffd, path, buf, sizeof(buf));
        lseek(ffd, 0, SEEK_SET);
        int outfd = memfd_new();
        unsigned long total = 32, Q = 8;
        unsigned long capacity = 0;
        CHECK(fr_dist_capacity_compute(total, Q, 1, &capacity), "guard cap");
        struct fr_dist_ctx g;
        CHECK(known_ctx_init(&g, ffd, outfd, 1, 2, Q, total, capacity,
                             0, 0, 0) == 0, "guard ctx");
        g.next_claim = capacity;   /* simulate an impossible/corrupt ticket */
        for (unsigned long i = 0; i < capacity; i++) {
            g.claim_off[i] = 0xAAAA0000ul + i;
            g.claim_len[i] = 0xBBBB0000ul + i;
            g.claim_node[i] = 0x5A5A;
            g.claim_done[i] = 0;
        }
        struct fr_dist_node_stat st; memset(&st, 0, sizeof(st));
        struct run_cfg rc = { &g, 0, &st };
        pthread_t th;
        CHECK(pthread_create(&th, NULL, run_exec, &rc) == 0, "guard thread");
        pthread_join(th, NULL);
        CHECK(g.failed == 1, "impossible ticket sets failed");
        CHECK(g.total_claims == 0 && g.next_publish == 0,
              "impossible ticket publishes nothing");
        CHECK(g.next_claim == capacity + 1, "impossible ticket consumed");
        for (unsigned long i = 0; i < capacity; i++) {
            CHECK(g.claim_off[i] == 0xAAAA0000ul + i &&
                  g.claim_len[i] == 0xBBBB0000ul + i &&
                  g.claim_node[i] == 0x5A5A && g.claim_done[i] == 0,
                  "impossible ticket touches no metadata");
        }
        ctx_arrays_free(&g);
        close(outfd); close(ffd); unlink(path);
    }

    if (fails == 0) {
        printf("ALL DPL KNOWN-SIZE FAA CORE CHECKS PASSED\n");
        return 0;
    }
    fprintf(stderr, "%d FAILURES\n", fails);
    return 1;
}
