/* WO-NUMA-DPL-FAKE-PUBLISHER-CONFORMANCE-1
 * TEST-ONLY fake production publisher + tests. NOT integrated. NOT real production.
 * No forkrun_ring.c / DPL modification. P belongs here, NOT ledger.
 *
 * WO-NUMA-DPL-IN-FLIGHT-ABORT-ROOT-CAUSE-1:
 *  - removed the fake_publish() recursive fp->mu lock (the observed hang);
 *  - removed nested fake-publisher -> ledger mutex ownership;
 *  - all waits are bounded and report diagnostics;
 *  - cases A-F use synchronized observations, not sleeps;
 *  - unknown external outcomes are explicitly unresolved until reconciled;
 *  - concurrent abort callers have one cleanup owner and one completion.
 */
#define _GNU_SOURCE
#include "dpl_reservation_ledger.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include <assert.h>

#define META_RING_SIZE 4096u
#define META_RING_HALF (META_RING_SIZE/2u)
#define CHECK(c) do{ if(!(c)){ fprintf(stderr,"FAIL %s:%d %s\n",__FILE__,__LINE__,#c); fails++; } }while(0)
static int fails=0;

#define WAIT_MS 10000

static void test_banner(const char *name) { printf("[ RUN ] %s\n", name); fflush(stdout); }
static void on_alarm(int sig) {
    (void)sig;
    static const char msg[] = "TEST WATCHDOG TIMEOUT\n";
    (void)!write(2, msg, sizeof(msg)-1);
    _exit(124);
}
static void join_bounded(pthread_t th, const char *what) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME,&ts);
    ts.tv_sec += WAIT_MS/1000;
    int rc = pthread_timedjoin_np(th,NULL,&ts);
    if (rc != 0) {
        fprintf(stderr,"FAIL join timeout: %s rc=%d\n",what,rc);
        fflush(stderr);
        _exit(124);
    }
}

enum fake_rc { FAKE_OK=0, FAKE_PRE_COMMIT_ERROR=-10, FAKE_POST_COMMIT_ERROR=-11, FAKE_BLOCKED=-12 };
enum fake_state { FP_NONE=0, FP_BLOCKED_Q, FP_BLOCKED_META, FP_COMMITTED, FP_POST_COMMIT_ERROR };

/* fake production model; P deliberately NOT in ledger */
struct fake_publisher {
    pthread_mutex_t mu;
    unsigned num_nodes;
    unsigned L;
    uint64_t *Q_n;
    uint64_t current_major;
    uint64_t oldest;
    int pinned;
    uint64_t *indexer_major;
    uint64_t *scan_claim_major;
    uint64_t committed_count;        /* exactly once per successfully published claim */
    uint64_t *major_by_claim;        /* not needed for ordered; tracks no cancel major */
    int fail_before_commit;          /* pre-commit injection */
    int fail_post_commit_notify;     /* post-commit notification injection */
    int last_state;
    /* deterministic synchronization points; no sleeps */
    int gate_before_commit, gate_after_commit;
    pthread_cond_t gate_cv;
    unsigned long callback_started, external_committed, outcome_reported, callback_completed;
    unsigned long gate_timeouts, gate_errors;
};

struct fp_stats {
    uint64_t Q_n, current_major, committed_count;
    unsigned long callback_started, external_committed, callback_completed;
};

static int fp_init(struct fake_publisher *fp, unsigned num_nodes, unsigned L) {
    memset(fp,0,sizeof(*fp)); fp->num_nodes=num_nodes; fp->L=L;
    fp->Q_n=calloc(num_nodes,sizeof(uint64_t)); fp->indexer_major=calloc(num_nodes,sizeof(uint64_t));
    fp->scan_claim_major=calloc(num_nodes,sizeof(uint64_t)); fp->major_by_claim=calloc(1,sizeof(uint64_t));
    fp->pinned=0; fp->oldest=fp->current_major=0;
    if(!fp->Q_n||!fp->indexer_major||!fp->scan_claim_major||!fp->major_by_claim) return -1;
    fp->gate_before_commit=0; fp->gate_after_commit=0;
    fp->callback_started=fp->external_committed=fp->outcome_reported=fp->callback_completed=0;
    fp->gate_timeouts=fp->gate_errors=0;
    if(pthread_mutex_init(&fp->mu,NULL)!=0) return -1;
    if(pthread_cond_init(&fp->gate_cv,NULL)!=0){ pthread_mutex_destroy(&fp->mu); return -1; }
    return 0;
}
static void fp_destroy(struct fake_publisher *fp){
    free(fp->Q_n);free(fp->indexer_major);free(fp->scan_claim_major);free(fp->major_by_claim);
    pthread_cond_destroy(&fp->gate_cv); pthread_mutex_destroy(&fp->mu);
}

/* Bounded wait on a gate. A timeout is recorded as a test failure and the
 * caller proceeds so the pipeline can still terminate (never an arbitrary sleep). */
static int fp_wait_gate_locked(struct fake_publisher *fp, int *gate) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME,&ts);
    ts.tv_sec += WAIT_MS/1000;
    while (*gate) {
        int rc = pthread_cond_timedwait(&fp->gate_cv,&fp->mu,&ts);
        if (rc == ETIMEDOUT) { fp->gate_timeouts++; return -1; }
        if (rc != 0) { fp->gate_errors++; return -1; }
    }
    return 0;
}

static int fp_wait_flag(struct fake_publisher *fp, unsigned long *flag, unsigned long target, const char *what) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME,&ts);
    ts.tv_sec += WAIT_MS/1000;
    pthread_mutex_lock(&fp->mu);
    while (*flag < target) {
        int rc = pthread_cond_timedwait(&fp->gate_cv,&fp->mu,&ts);
        if (rc != 0) {
            fprintf(stderr,"FAIL wait %s rc=%d flag=%lu target=%lu\n",what,rc,*flag,target);
            fails++;
            pthread_mutex_unlock(&fp->mu);
            return -1;
        }
    }
    pthread_mutex_unlock(&fp->mu);
    return 0;
}

static struct fp_stats fp_stats_get(struct fake_publisher *fp, unsigned node) {
    struct fp_stats st;
    pthread_mutex_lock(&fp->mu);
    st.Q_n=fp->Q_n[node]; st.current_major=fp->current_major; st.committed_count=fp->committed_count;
    st.callback_started=fp->callback_started; st.external_committed=fp->external_committed;
    st.callback_completed=fp->callback_completed;
    pthread_mutex_unlock(&fp->mu);
    return st;
}
static int fp_gate_ok(struct fake_publisher *fp) {
    pthread_mutex_lock(&fp->mu);
    int ok=(fp->gate_timeouts==0 && fp->gate_errors==0);
    pthread_mutex_unlock(&fp->mu);
    return ok;
}

/* publication linearization = under fp->mu, after checks, commit Q_n + current_major + committed_count.
 * Before: no major/queue; ledger U/U_n retained; pre-commit error returns MATERIALIZED via publish_fail.
 * After: no retry; current_major once; external Q_n reflected via ledger set_queue; then publish_success.
 * Post-commit notification error = FP_POST_COMMIT_ERROR after COMMIT; NOT pre-commit; NOT duplicate.
 * fp->mu is NEVER held while calling a ledger operation. */
static int fake_publish(struct dpl_ledger *l, struct fake_publisher *fp, uint64_t id, unsigned node) {
    (void)id;
    pthread_mutex_lock(&fp->mu);
    fp->callback_started++; pthread_cond_broadcast(&fp->gate_cv);
    if (node>=fp->num_nodes) { pthread_mutex_unlock(&fp->mu); return FAKE_PRE_COMMIT_ERROR; }
    /* deterministic before-commit gate */
    (void)fp_wait_gate_locked(fp,&fp->gate_before_commit);
    /* authoritative production checks */
    if (fp->Q_n[node] >= fp->L) { fp->last_state=FP_BLOCKED_Q; pthread_mutex_unlock(&fp->mu); return FAKE_BLOCKED; }
    uint64_t P = fp->pinned ? (fp->current_major - fp->oldest) : 0;
    (void)P;
    if (fp->pinned && !(fp->current_major < fp->oldest + META_RING_HALF)) { fp->last_state=FP_BLOCKED_META; pthread_mutex_unlock(&fp->mu); return FAKE_BLOCKED; }
    if (fp->fail_before_commit) { fp->last_state=FP_NONE; pthread_mutex_unlock(&fp->mu); return FAKE_PRE_COMMIT_ERROR; }

    /* LINEARIZATION POINT */
    fp->Q_n[node]++;
    fp->current_major++;                 /* exactly once; not cancelled */
    fp->committed_count++; fp->external_committed++; pthread_cond_broadcast(&fp->gate_cv);
    fp->last_state=FP_COMMITTED;
    int post = fp->fail_post_commit_notify;
    /* deterministic after-external-commit before set_queue/publish_committed gate */
    (void)fp_wait_gate_locked(fp,&fp->gate_after_commit);
    /* reflect external queue occupancy BEFORE retiring DPL U/U_n; allowed in-flight after fatal */
    uint64_t q = fp->Q_n[node];
    pthread_mutex_unlock(&fp->mu);       /* no fake-publisher lock across ledger call */
    (void)dpl_ledger_set_queue(l,node,q);
    pthread_mutex_lock(&fp->mu); fp->callback_completed++; pthread_cond_broadcast(&fp->gate_cv); pthread_mutex_unlock(&fp->mu);

    /* post-commit notification is separate; cannot retry */
    if (post) return FAKE_POST_COMMIT_ERROR;
    return FAKE_OK;
}

/* scanner claim reduces Q_n externally + ledger; no nested fake/ledger locks */
static void scanner_claim(struct dpl_ledger *l, struct fake_publisher *fp, unsigned node) {
    pthread_mutex_lock(&fp->mu);
    if(fp->Q_n[node]>0) fp->Q_n[node]--;
    uint64_t q=fp->Q_n[node];
    pthread_mutex_unlock(&fp->mu);
    (void)dpl_ledger_set_queue(l,node,q);
}

static void fp_gate_arm(struct fake_publisher *fp,int which){ pthread_mutex_lock(&fp->mu); if(which==0)fp->gate_before_commit=1; else fp->gate_after_commit=1; pthread_mutex_unlock(&fp->mu); }
static void fp_gate_disarm(struct fake_publisher *fp,int which){ pthread_mutex_lock(&fp->mu); if(which==0)fp->gate_before_commit=0; else fp->gate_after_commit=0; pthread_cond_broadcast(&fp->gate_cv); pthread_mutex_unlock(&fp->mu); }
static void fp_set_fail_before_commit(struct fake_publisher *fp,int v){ pthread_mutex_lock(&fp->mu); fp->fail_before_commit=v; pthread_mutex_unlock(&fp->mu); }
static void fp_set_fail_post_commit(struct fake_publisher *fp,int v){ pthread_mutex_lock(&fp->mu); fp->fail_post_commit_notify=v; pthread_mutex_unlock(&fp->mu); }

/* test scaffolding invariant */
static void inv(struct dpl_ledger *l, struct fake_publisher *fp) {
    CHECK(dpl_ledger_check_invariants(l)==DPL_OK);
    if (fp) { /* ledger Q_n synced in tests where applicable */ }
}

/* Bounded observation of abort owner/follower state. This is a synchronized
 * snapshot spin, not a sleep and not a correctness mechanism. */
static int ledger_wait_state(struct dpl_ledger *l, int want, uint64_t min, int timeout_ms) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC,&start);
    for (;;) {
        struct dpl_ledger_snapshot s;
        int rc = dpl_ledger_snapshot(l,&s,NULL,NULL);
        if (rc != DPL_OK) { fprintf(stderr,"FAIL snapshot in wait rc=%d\n",rc); fails++; return -1; }
        int hit = (want==0) ? s.abort_in_progress :
                  (want==1) ? s.abort_complete :
                              (s.abort_followers>=min);
        if (hit) return 0;
        clock_gettime(CLOCK_MONOTONIC,&now);
        long elapsed=(now.tv_sec-start.tv_sec)*1000L+(now.tv_nsec-start.tv_nsec)/1000000L;
        if (elapsed>=timeout_ms) {
            fprintf(stderr,"FAIL ledger wait want=%d min=%llu timeout: fatal=%d inprog=%d complete=%d inflight=%u unknown=%u owners=%llu followers=%llu\n",
                    want,(unsigned long long)min,s.fatal,s.abort_in_progress,s.abort_complete,
                    s.publishing_in_flight,s.publishing_unknown,
                    (unsigned long long)s.abort_owners,(unsigned long long)s.abort_followers);
            fails++;
            return -1;
        }
        sched_yield();
    }
}

/* ---------- successful publication ---------- */
static void test_successful_publication(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,4,8)==DPL_OK); struct fake_publisher fp; CHECK(fp_init(&fp,1,4)==0);
    uint64_t id=999;
    CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
    CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
    uint64_t before_major=fp.current_major; uint64_t before_Q=fp.Q_n[0];
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,4)==DPL_OK);
    CHECK(l.U==1 && l.U_n[0]==1);                         /* PUBLISHING retains */
    CHECK(fake_publish(&l,&fp,id,0)==FAKE_OK);
    CHECK(fp.current_major==before_major+1 && fp.Q_n[0]==before_Q+1 && fp.committed_count==1); /* exactly once */
    /* after queue commit + before retire: temporary conservative double count; no undercount */
    CHECK(l.U==1 && l.U_n[0]==1);
    CHECK(dpl_ledger_publish_success(&l,id)==DPL_OK);
    CHECK(l.U==0 && l.U_n[0]==0);                         /* only Q_n counts */
    CHECK(fp.Q_n[0]==1);
    /* next ordered claim eligible after next_publish advance */
    uint64_t id2; CHECK(dpl_ledger_admit(&l,0,0,&id2)==DPL_OK); CHECK(id2==id+1); CHECK(l.next_publish==id+1);
    inv(&l,&fp); fp_destroy(&fp); dpl_ledger_destroy(&l);
}

/* ---------- failure before commit ---------- */
static void test_failure_before_commit(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,4,8)==DPL_OK); struct fake_publisher fp; CHECK(fp_init(&fp,1,4)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_materialize(&l,id)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    uint64_t m=fp.current_major,q=fp.Q_n[0],c=fp.committed_count;
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,4)==DPL_OK);
    fp_set_fail_before_commit(&fp,1);
    CHECK(fake_publish(&l,&fp,id,0)==FAKE_PRE_COMMIT_ERROR);
    CHECK(fp.current_major==m && fp.Q_n[0]==q && fp.committed_count==c);   /* no commit */
    CHECK(dpl_ledger_publish_fail(&l,id)==DPL_OK);                        /* PUBLISHING->MATERIALIZED */
    CHECK(l.U==1 && l.U_n[0]==1);                                         /* U/U_n held */
    CHECK(fp.current_major==m && fp.Q_n[0]==q);                           /* unchanged */
    /* retry exactly once */
    fp_set_fail_before_commit(&fp,0);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,4)==DPL_OK);
    CHECK(fake_publish(&l,&fp,id,0)==FAKE_OK);
    CHECK(dpl_ledger_publish_success(&l,id)==DPL_OK);
    CHECK(fp.current_major==m+1 && fp.committed_count==c+1);              /* retry once, no dup */
    inv(&l,&fp); fp_destroy(&fp); dpl_ledger_destroy(&l);
}

/* ---------- failure after commit ---------- */
static void test_failure_after_commit(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,4,8)==DPL_OK); struct fake_publisher fp; CHECK(fp_init(&fp,1,4)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_materialize(&l,id)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,4)==DPL_OK);
    fp_set_fail_post_commit(&fp,1);
    uint64_t m=fp.current_major;
    int rc=fake_publish(&l,&fp,id,0);
    CHECK(rc==FAKE_POST_COMMIT_ERROR);                                    /* post-commit notify error */
    CHECK(fp.current_major==m+1 && fp.Q_n[0]==1 && fp.committed_count==1);/* committed */
    /* NOT retry; NOT publish_fail. external Q reflected; irreversible publish_committed; notify_failed. */
    CHECK(dpl_ledger_publish_committed(&l,id)==DPL_OK);
    CHECK(l.U==0 && l.U_n[0]==0);                                         /* committed Q only; no reverse */
    CHECK(dpl_ledger_publish_fail(&l,id)==DPL_ERR_FATAL);                 /* pre-commit API rejected after commit */
    CHECK(l.next_publish==id);                                            /* not advanced; no retry; no duplicate */
    CHECK(dpl_ledger_notify_failed(&l,id)==DPL_OK);                       /* COMMITTED_ERROR + fatal */
    CHECK(dpl_ledger_is_fatal(&l)); CHECK(fp.Q_n[0]==1); CHECK(fp.committed_count==1);
    CHECK(dpl_ledger_cancel(&l,id)==DPL_ERR_FATAL);                         /* committed cannot cancel as unpublished */
    CHECK(l.R==1 && l.next_publish==id);                                  /* descriptor not reused before ordered resolution */
    CHECK(dpl_ledger_publish_begin(&l,id,0,1,8)==DPL_ERR_FATAL);          /* later claim blocked */
    CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_ERR_FATAL);
    CHECK(dpl_ledger_abort(&l)==DPL_OK);                                  /* ordered drain; no double release */
    CHECK(l.R==0 && l.next_publish==l.next_claim && l.U==0); CHECK(fp.Q_n[0]==1);
    inv(&l,&fp); fp_destroy(&fp); dpl_ledger_destroy(&l);
}

/* ---------- external queue accounting + concurrent admission ---------- */
struct admit_arg { struct dpl_ledger *l; struct fake_publisher *fp; unsigned node; int iters; };
static void *admit_thread(void *p){ struct admit_arg *a=p; uint64_t id; for(int i=0;i<a->iters;i++){ if(dpl_ledger_admit(a->l,a->node,a->node,&id)==DPL_OK){ /* no publish; just admission race */ } } return NULL; }

static void test_external_queue_accounting(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,64)==DPL_OK); struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
    /* concurrent admission while publication occurs */
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_materialize(&l,id)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(l.Q_n[0]==0 && l.U_n[0]==1);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);
    CHECK(fake_publish(&l,&fp,id,0)==FAKE_OK);
    /* after queue commit, before retire: Q_n + U_n conservative; no undercount */
    CHECK(l.Q_n[0]==1 && l.U_n[0]==1);
    CHECK(dpl_ledger_publish_success(&l,id)==DPL_OK);
    CHECK(l.Q_n[0]==1 && l.U_n[0]==0);                                   /* only Q_n */
    /* scanner claim reduces Q_n; admission resumes if accounting permits */
    scanner_claim(&l,&fp,0); CHECK(l.Q_n[0]==0);
    uint64_t id2; CHECK(dpl_ledger_admit(&l,0,0,&id2)==DPL_OK); inv(&l,&fp);

    /* concurrent set_queue/set_limit + admission under documented locking */
    pthread_t th[8]; struct admit_arg a={.l=&l,.fp=&fp,.node=0,.iters=50};
    for(int i=0;i<4;i++) CHECK(pthread_create(&th[i],NULL,admit_thread,&a)==0);
    CHECK(dpl_ledger_set_limit(&l,8)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK); /* serialized; no undercount check; existing not invalidated */
    for(int i=0;i<4;i++) join_bounded(th[i],"admit_thread");
    CHECK(l.U>=1); inv(&l,&fp); /* no undercount; invariant */
    fp_destroy(&fp); dpl_ledger_destroy(&l);
}

/* ---------- descriptor pressure + ordered cancellation ---------- */
static void test_descriptor_pressure_ordered_cancellation(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,64,4)==DPL_OK); /* C_claims=4 */
    uint64_t ids[16]; int n=0;
    /* blocked earliest claim id=0 RESERVED */
    CHECK(dpl_ledger_admit(&l,0,0,&ids[n])==DPL_OK); n++;
    /* allocate later + cancel many later; tokens released but descriptors occupied */
    for(int i=0;i<3;i++){ CHECK(dpl_ledger_admit(&l,0,0,&ids[n])==DPL_OK); n++; }
    CHECK(l.R==4 && l.U==4);
    for(int i=1;i<4;i++){ CHECK(dpl_ledger_cancel(&l,ids[i])==DPL_OK); }
    CHECK(l.U==1); CHECK(l.R==4);                         /* small U != small R */
    CHECK(dpl_ledger_admit(&l,0,0,&ids[n])==DPL_ERR_FULL);/* R==C_claims */
    CHECK(l.R==4);
    /* resolve earliest then cancelled ordered; recover only after ordered */
    CHECK(dpl_ledger_cancel(&l,ids[0])==DPL_OK);          /* earliest cancelled */
    CHECK(dpl_ledger_resolve_cancelled(&l,ids[0])==DPL_OK);
    for(int i=1;i<4;i++) CHECK(dpl_ledger_resolve_cancelled(&l,ids[i])==DPL_OK);
    CHECK(l.R==0 && l.next_publish==4 && l.U==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(id==4); CHECK(l.R==1); inv(&l,NULL); dpl_ledger_destroy(&l);
}

/* ---------- metadata lifetime simulation ---------- */
static void test_metadata_lifetime(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,2,128,1024)==DPL_OK); struct fake_publisher fp; CHECK(fp_init(&fp,2,128)==0);
    /* unpinned first publication */
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_materialize(&l,id)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(!fp.pinned); CHECK(dpl_ledger_publish_begin(&l,id,0,0,128)==DPL_OK); CHECK(fake_publish(&l,&fp,id,0)==FAKE_OK); CHECK(dpl_ledger_publish_success(&l,id)==DPL_OK);
    CHECK(fp.current_major==1); CHECK(fp.Q_n[0]==1);
    scanner_claim(&l,&fp,0); /* drain -> unpinned */
    fp.pinned=0; fp.oldest=fp.current_major;

    /* idle node first publication; stale per-node progress; oldest pinning */
    uint64_t M=fp.current_major;                         /* large distance possible */
    /* make node1 idle; then first publish to idle node1 */
    uint64_t id2; CHECK(dpl_ledger_admit(&l,1,1,&id2)==DPL_OK); CHECK(dpl_ledger_materialize(&l,id2)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,1,0)==DPL_OK);
    /* simulate pinned with stale oldest from idle node */
    fp.pinned=1; fp.oldest=fp.indexer_major[1] < fp.scan_claim_major[1] ? fp.indexer_major[1] : fp.scan_claim_major[1]; if(fp.oldest>M) fp.oldest=M;
    uint64_t P_before = fp.pinned ? (fp.current_major - fp.oldest) : 0;
    /* authoritative meta check; P fake not ledger */
    if(fp.pinned && !(fp.current_major < fp.oldest + META_RING_HALF)){ /* would block; restore oldest */ fp.oldest=fp.current_major; }
    CHECK(dpl_ledger_publish_begin(&l,id2,1,0,128)==DPL_OK); int rc=fake_publish(&l,&fp,id2,1);
    CHECK(rc==FAKE_OK || rc==FAKE_BLOCKED);
    if(rc==FAKE_OK){ CHECK(fp.current_major==M+1); CHECK(dpl_ledger_publish_success(&l,id2)==DPL_OK); }
    else { CHECK(dpl_ledger_publish_fail(&l,id2)==DPL_OK); CHECK(dpl_ledger_cancel(&l,id2)==DPL_OK); CHECK(dpl_ledger_resolve_cancelled(&l,id2)==DPL_OK); }
    /* P half-ring + oldest restoring eligibility */
    fp.oldest=fp.current_major; fp.pinned=0; /* restores */
    /* publication blocked by half-ring then restored (separate ledger; no re-init leak) */
    struct dpl_ledger l3; CHECK(dpl_ledger_init(&l3,1,128,8)==DPL_OK);
    struct fake_publisher fp2; CHECK(fp_init(&fp2,1,128)==0); fp2.pinned=1; fp2.current_major=META_RING_HALF; fp2.oldest=0;
    uint64_t id3; CHECK(dpl_ledger_admit(&l3,0,0,&id3)==DPL_OK); CHECK(dpl_ledger_materialize(&l3,id3)==DPL_OK); CHECK(dpl_ledger_set_queue(&l3,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l3,id3,0,0,128)==DPL_OK);
    /* NOTE ledger `publish_begin` doesn't check meta; fake does. pre-commit blocked -> publish_fail. */
    int rc2=fake_publish(&l3,&fp2,id3,0); CHECK(rc2==FAKE_BLOCKED);
    CHECK(dpl_ledger_publish_fail(&l3,id3)==DPL_OK);
    /* oldest advance restores */ fp2.oldest=1;
    CHECK(dpl_ledger_publish_begin(&l3,id3,0,0,128)==DPL_OK);
    CHECK(fake_publish(&l3,&fp2,id3,0)==FAKE_OK);
    CHECK(dpl_ledger_publish_success(&l3,id3)==DPL_OK); CHECK(fp2.current_major==META_RING_HALF+1);
    (void)P_before;
    fp_destroy(&fp); fp_destroy(&fp2);
    dpl_ledger_destroy(&l); dpl_ledger_destroy(&l3);
}

/* fatal shutdown releases uncommitted once; committed not double released */
static void test_fatal_shutdown(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,16,8)==DPL_OK); struct fake_publisher fp; CHECK(fp_init(&fp,1,16)==0);
    uint64_t a,b,c;
    CHECK(dpl_ledger_admit(&l,0,0,&a)==DPL_OK); CHECK(dpl_ledger_admit(&l,0,0,&b)==DPL_OK); CHECK(dpl_ledger_admit(&l,0,0,&c)==DPL_OK);
    /* a committed; b/c uncommitted */
    CHECK(dpl_ledger_materialize(&l,a)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l,a,0,0,16)==DPL_OK); CHECK(fake_publish(&l,&fp,a,0)==FAKE_OK); CHECK(dpl_ledger_publish_committed(&l,a)==DPL_OK);
    uint64_t U_after_commit=l.U; uint64_t Q=fp.Q_n[0];
    CHECK(dpl_ledger_abort(&l)==DPL_OK);
    CHECK(dpl_ledger_is_fatal(&l) && l.U==0 && l.U_n[0]==0 && l.R==0 && l.next_publish==l.next_claim);
    CHECK(fp.Q_n[0]==Q); CHECK(U_after_commit==2); /* no undercount; committed Q external */
    CHECK(dpl_ledger_admit(&l,0,0,&a)==DPL_ERR_FATAL); CHECK(dpl_ledger_publish_begin(&l,a,0,0,16)==DPL_ERR_FATAL);
    inv(&l,&fp); fp_destroy(&fp); dpl_ledger_destroy(&l);
}

/* WO-NUMA-DPL-POST-COMMIT-FAILURE-ADVERSARIAL-TEST-1
 * exact adversarial: committed + post-commit notify failure cannot retry/rollback.
 * + uncommitted `b` for fatal abort; + precommit control. NO ledger change. */
static void test_post_commit_failure_adversarial(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,16,8)==DPL_OK);
    struct fake_publisher fp; CHECK(fp_init(&fp,1,16)==0);
    uint64_t a=999, b=999;
    /* 1 admit a */
    CHECK(dpl_ledger_admit(&l,0,0,&a)==DPL_OK);
    /* also admit later uncommitted b BEFORE fatal latching */
    CHECK(dpl_ledger_admit(&l,0,0,&b)==DPL_OK);
    CHECK(l.U==2 && l.U_n[0]==2);
    /* 2 materialize a */
    CHECK(dpl_ledger_materialize(&l,a)==DPL_OK);
    /* 3 enter PUBLISHING */
    CHECK(l.next_publish==a); CHECK(dpl_ledger_publish_begin(&l,a,0,0,16)==DPL_OK);
    /* 4 commit fake production queue entry; 5 advance current_major exactly once */
    fp.Q_n[0]++; fp.current_major++; fp.committed_count++;
    uint64_t major=fp.current_major; uint64_t q=fp.Q_n[0]; uint64_t committed=fp.committed_count;
    CHECK(major==1 && q==1 && committed==1);
    /* 6 reflect increased external Q_n */
    CHECK(dpl_ledger_set_queue(&l,0,q)==DPL_OK);
    /* 7 publish_committed */
    CHECK(dpl_ledger_publish_committed(&l,a)==DPL_OK);
    /* committed token already retired once; b still uncommitted */
    uint64_t U_after_commit=l.U; uint64_t U_n_after_commit=l.U_n[0];
    uint64_t R_after_commit=l.R; uint64_t np_after_commit=l.next_publish;
    CHECK(U_after_commit==1 && U_n_after_commit==1);                       /* only b */
    CHECK(R_after_commit==2 && np_after_commit==a);
    /* 8 simulate notification failure; 9 notify_failed latches fatal */
    int notification_failed=1; CHECK(notification_failed==1);
    CHECK(dpl_ledger_notify_failed(&l,a)==DPL_OK);
    CHECK(dpl_ledger_is_fatal(&l)); CHECK(l.fatal==1);
    uint64_t q_fatal=fp.Q_n[0]; uint64_t major_fatal=fp.current_major; uint64_t committed_fatal=fp.committed_count;
    uint64_t U_fatal=l.U; uint64_t U_n_fatal=l.U_n[0]; uint64_t R_fatal=l.R; uint64_t np_fatal=l.next_publish; uint64_t nc_fatal=l.next_claim;
    /* 10 invalid publish_fail same claim -> rejected; no rollback; no duplicate */
    CHECK(dpl_ledger_publish_fail(&l,a)!=DPL_OK);                         /* rejected */
    /* claim remains committed nonretryable; Q/major/committed unchanged */
    CHECK(fp.Q_n[0]==q_fatal && fp.Q_n[0]==q); CHECK(fp.current_major==major_fatal && fp.current_major==major); CHECK(fp.committed_count==committed_fatal && fp.committed_count==committed);
    /* no token released twice; U==sum; R/next_publish consistent committed-error */
    CHECK(l.U==U_fatal); CHECK(l.U_n[0]==U_n_fatal); CHECK(U_fatal==U_n_fatal); CHECK(l.U == l.U_n[0]);
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK); CHECK(l.U==U_after_commit && l.U_n[0]==U_n_after_commit);
    CHECK(l.R==R_fatal && l.next_publish==np_fatal && l.next_claim==nc_fatal); CHECK(l.R==2 && l.next_publish==a && l.next_publish + l.R==l.next_claim);
    CHECK(dpl_ledger_is_fatal(&l));
    /* no later publish; no second fake metadata entry for original */
    CHECK(dpl_ledger_publish_begin(&l,a,0,q,16)==DPL_ERR_FATAL); CHECK(dpl_ledger_publish_begin(&l,b,0,q,16)==DPL_ERR_FATAL);
    CHECK(dpl_ledger_publish_committed(&l,a)==DPL_ERR_FATAL); CHECK(fp.current_major==major && fp.committed_count==committed && fp.Q_n[0]==q);
    CHECK(dpl_ledger_notify_failed(&l,a)!=DPL_OK);                        /* no double token; no change */
    CHECK(fp.current_major==major && fp.committed_count==committed && fp.Q_n[0]==q);
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    /* documented fatal abort: release remaining uncommitted once; committed stays; no double */
    uint64_t U_before_abort=l.U; uint64_t Q_before_abort=fp.Q_n[0]; uint64_t R_before_abort=l.R; uint64_t committed_before_abort=fp.committed_count;
    CHECK(dpl_ledger_abort(&l)==DPL_OK);
    CHECK(dpl_ledger_is_fatal(&l) && l.U==0 && l.U_n[0]==0 && l.R==0 && l.next_publish==l.next_claim);
    CHECK(fp.Q_n[0]==Q_before_abort); CHECK(fp.committed_count==committed_before_abort && fp.current_major==major);
    CHECK(U_before_abort==1 && R_before_abort==2);                        /* b was uncommitted; a committed-error */
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    CHECK(dpl_ledger_admit(&l,0,0,&a)==DPL_ERR_FATAL);                    /* no premature reuse */
    inv(&l,&fp); fp_destroy(&fp); dpl_ledger_destroy(&l);
}

/* control: ordinary failure BEFORE external commitment -> MATERIALIZED + retry; no Q/major/token changes */
static void test_precommit_retry_control(void) {
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,16,8)==DPL_OK); struct fake_publisher fp; CHECK(fp_init(&fp,1,16)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_materialize(&l,id)==DPL_OK); CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    uint64_t q=fp.Q_n[0]; uint64_t major=fp.current_major; uint64_t committed=fp.committed_count; uint64_t U=l.U;
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,16)==DPL_OK);
    /* no external commit; precommit notification/publish failure */
    CHECK(dpl_ledger_publish_fail(&l,id)==DPL_OK);
    CHECK(l.claims[id%8].state==DPL_CLAIM_MATERIALIZED);                  /* MATERIALIZED */
    CHECK(l.U==U && l.U_n[0]==1); CHECK(fp.Q_n[0]==q && fp.current_major==major && fp.committed_count==committed);
    /* retry */
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,16)==DPL_OK);
    fp.Q_n[0]++; fp.current_major++; fp.committed_count++; CHECK(dpl_ledger_set_queue(&l,0,fp.Q_n[0])==DPL_OK);
    CHECK(dpl_ledger_publish_committed(&l,id)==DPL_OK); CHECK(dpl_ledger_notify_success(&l,id)==DPL_OK);
    CHECK(fp.current_major==major+1 && fp.committed_count==committed+1);  /* exactly once */
    CHECK(l.U==0 && l.U_n[0]==0 && l.R==0); inv(&l,&fp); fp_destroy(&fp); dpl_ledger_destroy(&l);
}

/* WO-NUMA-DPL-NOTIFICATION-TERMINAL-RACE-1 test-only race.
 * concurrent notify_success + notify_failed same PUBLISHED. no ledger change. */
struct term_race_arg { struct dpl_ledger *l; uint64_t id; int success; int rc;
                       pthread_mutex_t *start_mu; pthread_cond_t *start_cv; int *start; };
static void *term_race_thread(void *p) {
    struct term_race_arg *a=p;
    pthread_mutex_lock(a->start_mu); while(!*a->start) pthread_cond_wait(a->start_cv,a->start_mu); pthread_mutex_unlock(a->start_mu);
    a->rc = a->success ? dpl_ledger_notify_success(a->l,a->id) : dpl_ledger_notify_failed(a->l,a->id);
    return NULL;
}

static void test_notification_terminal_race(void) {
    enum { RACE_ITERS=200 };
    unsigned long success_wins=0, failed_wins=0;
    for(int iter=0; iter<RACE_ITERS; iter++) {
        struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,16,8)==DPL_OK);
        struct fake_publisher fp; CHECK(fp_init(&fp,1,16)==0);
        uint64_t id=999;
        /* admit + materialize + publishing */
        CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
        CHECK(l.next_publish==id); CHECK(dpl_ledger_publish_begin(&l,id,0,0,16)==DPL_OK);
        /* commit exactly one fake production queue entry; current_major+1; committed+1 */
        fp.Q_n[0]++; fp.current_major++; fp.committed_count++; uint64_t q=fp.Q_n[0]; uint64_t major=fp.current_major; uint64_t committed=fp.committed_count;
        CHECK(major==1 && committed==1 && q==1); CHECK(dpl_ledger_set_queue(&l,0,q)==DPL_OK); CHECK(dpl_ledger_publish_committed(&l,id)==DPL_OK);
        /* PUBLISHED token retired; U==sum; R; next_publish; Q/major/committed */
        CHECK(l.claims[id%8].state==DPL_CLAIM_PUBLISHED && l.claims[id%8].token_held==0); CHECK(l.U==0 && l.U_n[0]==0);
        CHECK(l.R==1 && l.next_publish==id && l.next_claim==id+1 && l.next_publish + l.R==l.next_claim); CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
        CHECK(fp.Q_n[0]==q && fp.current_major==major && fp.committed_count==committed);
        uint64_t q0=fp.Q_n[0]; uint64_t major0=fp.current_major; uint64_t committed0=fp.committed_count; uint64_t lq=l.Q_n[0];

        pthread_mutex_t start_mu=PTHREAD_MUTEX_INITIALIZER; pthread_cond_t start_cv=PTHREAD_COND_INITIALIZER; int start=0;
        pthread_t ta,tb; struct term_race_arg aa={.l=&l,.id=id,.success=1,.rc=-999,.start_mu=&start_mu,.start_cv=&start_cv,.start=&start};
        struct term_race_arg ab={.l=&l,.id=id,.success=0,.rc=-999,.start_mu=&start_mu,.start_cv=&start_cv,.start=&start};
        CHECK(pthread_create(&ta,NULL,term_race_thread,&aa)==0); CHECK(pthread_create(&tb,NULL,term_race_thread,&ab)==0);
        pthread_mutex_lock(&start_mu); start=1; pthread_cond_broadcast(&start_cv); pthread_mutex_unlock(&start_mu); /* proper gate; no sleeps */
        join_bounded(ta,"term race notify_success"); join_bounded(tb,"term race notify_failed");
        pthread_mutex_destroy(&start_mu); pthread_cond_destroy(&start_cv);

        int succ=aa.rc==DPL_OK, fail=ab.rc==DPL_OK; int other=aa.rc!=DPL_OK, otherfail=ab.rc!=DPL_OK;
        CHECK(succ + fail == 1);                                              /* exactly one terminal success */
        CHECK((succ && otherfail) || (fail && other));                        /* loser rejected */
        /* no Q/major/committed changes; no token double; checked next_claim==next_publish+R */
        CHECK(fp.Q_n[0]==q0 && fp.current_major==major0 && fp.committed_count==committed0 && l.Q_n[0]==lq);
        CHECK(l.U==0 && l.U_n[0]==0); CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
        CHECK(l.next_claim==l.next_publish + l.R);

        if (succ) {
            success_wins++;
            /* success winner: resolved once; R-- once; next_publish once; fatal unset; notify_failed rejected */
            CHECK(l.claims[id%8].state==DPL_CLAIM_FREE); CHECK(l.R==0 && l.next_publish==id+1 && !dpl_ledger_is_fatal(&l)); CHECK(ab.rc!=DPL_OK);
            /* stale ID after descriptor reuse */
            uint64_t new_id=999; CHECK(dpl_ledger_admit(&l,0,0,&new_id)==DPL_OK); CHECK(new_id==id+1);
            struct dpl_claim snap=l.claims[new_id%8]; uint64_t U=l.U; uint64_t U_n=l.U_n[0]; uint64_t R=l.R; uint64_t np=l.next_publish; uint64_t nc=l.next_claim;
            CHECK(dpl_ledger_notify_failed(&l,id)!=DPL_OK);                    /* late old id rejected */
            CHECK(memcmp(&snap,&l.claims[new_id%8],sizeof(snap))==0);         /* new claim unchanged */
            CHECK(l.U==U && l.U_n[0]==U_n && l.R==R && l.next_publish==np && l.next_claim==nc && !dpl_ledger_is_fatal(&l)); CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
        } else {
            failed_wins++;
            /* failed winner: COMMITTED_ERROR; fatal; R consistent; next_publish not through; notify_success rejected */
            CHECK(fail); CHECK(l.claims[id%8].state==DPL_CLAIM_COMMITTED_ERROR && l.claims[id%8].token_held==0); CHECK(l.fatal==1);
            CHECK(l.R==1 && l.next_publish==id && l.next_claim==id+1 && l.next_publish + l.R==l.next_claim); CHECK(aa.rc!=DPL_OK);
            CHECK(dpl_ledger_publish_begin(&l,id,0,q0,16)==DPL_ERR_FATAL);     /* later claims blocked */
            uint64_t Q=fp.Q_n[0]; uint64_t U=l.U; uint64_t R=l.R; uint64_t np=l.next_publish; uint64_t nc=l.next_claim;
            CHECK(dpl_ledger_abort(&l)==DPL_OK);                               /* committed not re-released; Q remains */
            CHECK(fp.Q_n[0]==Q); CHECK(l.U==0 && l.U_n[0]==0 && l.R==0 && l.next_publish==l.next_claim && l.next_claim==nc); CHECK(U==0 && R==1 && np==id);
            CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
        }
        inv(&l,&fp); fp_destroy(&fp); dpl_ledger_destroy(&l);
    }
    CHECK(success_wins + failed_wins == RACE_ITERS);
    printf("notification-terminal-race: iters=%d success_wins=%lu failed_wins=%lu\n",RACE_ITERS,success_wins,failed_wins);
}

/* ================= in-flight publication / abort ================= */

struct fake_pub_thread_arg {
    struct dpl_ledger *l; struct fake_publisher *fp; uint64_t id; unsigned node;
    int rc;          /* fake_publish result */
    int ledger_rc;   /* publish_fail/committed/unknown result */
    int notify_rc;   /* notify_success/failed result, -999 if not called */
    int do_committed;/* 1: report commit on a committed outcome */
    int do_notify;   /* 1: also run the post-commit notification */
};
static void *fake_pub_thread(void *p) {
    struct fake_pub_thread_arg *a=p;
    a->ledger_rc=-999; a->notify_rc=-999;
    a->rc=fake_publish(a->l,a->fp,a->id,a->node);
    if (a->rc==FAKE_OK && a->do_committed) {
        a->ledger_rc=dpl_ledger_publish_committed(a->l,a->id);
        if (a->do_notify) a->notify_rc=dpl_ledger_notify_success(a->l,a->id);
    } else if (a->rc==FAKE_POST_COMMIT_ERROR) {
        a->ledger_rc=dpl_ledger_publish_committed(a->l,a->id);
        if (a->do_notify) a->notify_rc=dpl_ledger_notify_failed(a->l,a->id);
    } else if (a->rc!=FAKE_OK) {
        a->ledger_rc=dpl_ledger_publish_fail(a->l,a->id);
    }
    pthread_mutex_lock(&a->fp->mu); a->fp->outcome_reported++; pthread_mutex_unlock(&a->fp->mu);
    return NULL;
}

struct abort_arg { struct dpl_ledger *l; int rc; };
static void *abort_thread_fn(void *p){ struct abort_arg *a=p; a->rc=dpl_ledger_abort(a->l); return NULL; }

/* Case A: abort before publication begins; mixed RESERVED/MATERIALIZED/CANCELLED drain once */
static void test_inflight_case_a(void){
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,2,8,8)==DPL_OK);
    uint64_t a,b,c;
    CHECK(dpl_ledger_admit(&l,0,0,&a)==DPL_OK);
    CHECK(dpl_ledger_admit(&l,1,1,&b)==DPL_OK);
    CHECK(dpl_ledger_admit(&l,0,0,&c)==DPL_OK);
    CHECK(dpl_ledger_materialize(&l,a)==DPL_OK);
    CHECK(dpl_ledger_cancel(&l,b)==DPL_OK);
    uint64_t U=l.U, R=l.R;
    CHECK(U==2 && R==3);
    CHECK(dpl_ledger_abort(&l)==DPL_OK);
    struct dpl_ledger_snapshot s; uint64_t un[2],qn[2];
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
    CHECK(s.abort_owners==1 && s.abort_followers==0);
    CHECK(s.U==0 && s.R==0 && s.next_publish==s.next_claim);
    CHECK(s.publishing_in_flight==0 && s.publishing_unknown==0);
    CHECK(un[0]==0 && un[1]==0 && qn[0]==0 && qn[1]==0);
    CHECK(dpl_ledger_publish_begin(&l,a,0,0,8)==DPL_ERR_FATAL);
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    CHECK(dpl_ledger_destroy(&l)==DPL_OK);
}

/* Case B: abort after publish_begin, before external commit.
 * Callback and abort are separate threads; the coordinator releases the gate. */
static void test_inflight_case_b(void){
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,8)==DPL_OK);
    struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
    CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
    CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);
    fp_gate_arm(&fp,0);
    fp_set_fail_before_commit(&fp,1);
    struct fake_pub_thread_arg pa={.l=&l,.fp=&fp,.id=id,.node=0,.rc=-999,.ledger_rc=-999,.notify_rc=-999,.do_committed=0,.do_notify=0};
    pthread_t pub; CHECK(pthread_create(&pub,NULL,fake_pub_thread,&pa)==0);
    CHECK(fp_wait_flag(&fp,&fp.callback_started,1,"caseB callback_started")==0);
    struct abort_arg ab={.l=&l,.rc=-999}; pthread_t abt;
    CHECK(pthread_create(&abt,NULL,abort_thread_fn,&ab)==0);
    CHECK(ledger_wait_state(&l,0,0,WAIT_MS)==0);       /* abort owner latched fatal and is waiting */
    struct dpl_ledger_snapshot s; uint64_t un[1],qn[1];
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_in_progress && !s.abort_complete);
    CHECK(s.publishing_in_flight==1 && s.publishing_unknown==0);
    CHECK(s.U==1 && un[0]==1 && s.R==1 && s.next_publish==id);
    struct dpl_claim c; CHECK(dpl_ledger_claim_get(&l,id,&c)==DPL_OK);
    CHECK(c.state==DPL_CLAIM_PUBLISHING && c.token_held && c.in_flight);
    struct fp_stats st=fp_stats_get(&fp,0);
    CHECK(st.Q_n==0 && st.current_major==0 && st.committed_count==0);
    fp_gate_disarm(&fp,0);
    join_bounded(pub,"caseB callback"); join_bounded(abt,"caseB abort");
    CHECK(ab.rc==DPL_OK);
    CHECK(pa.rc==FAKE_PRE_COMMIT_ERROR);
    CHECK(pa.ledger_rc==DPL_OK);                       /* publish_fail accepted after fatal */
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
    CHECK(s.abort_owners==1 && s.abort_followers==0);
    CHECK(s.U==0 && un[0]==0 && s.R==0 && s.next_publish==s.next_claim);
    CHECK(s.publishing_in_flight==0 && s.publishing_unknown==0);
    CHECK(qn[0]==0);
    st=fp_stats_get(&fp,0);
    CHECK(st.Q_n==0 && st.current_major==0 && st.committed_count==0);
    CHECK(dpl_ledger_claim_get(&l,id,&c)!=DPL_OK);     /* descriptor recycled/cleared */
    CHECK(fp_gate_ok(&fp));
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    CHECK(dpl_ledger_destroy(&l)==DPL_OK);
    fp_destroy(&fp);
}

/* Case C: abort after external commit, before publish_committed.
 * Callback and abort are separate threads; the coordinator releases the gate. */
static void test_inflight_case_c(void){
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,8)==DPL_OK);
    struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
    CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
    CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);
    fp_gate_arm(&fp,1);
    struct fake_pub_thread_arg pa={.l=&l,.fp=&fp,.id=id,.node=0,.rc=-999,.ledger_rc=-999,.notify_rc=-999,.do_committed=1,.do_notify=0};
    pthread_t pub; CHECK(pthread_create(&pub,NULL,fake_pub_thread,&pa)==0);
    CHECK(fp_wait_flag(&fp,&fp.external_committed,1,"caseC external_committed")==0);
    struct abort_arg ab={.l=&l,.rc=-999}; pthread_t abt;
    CHECK(pthread_create(&abt,NULL,abort_thread_fn,&ab)==0);
    CHECK(ledger_wait_state(&l,0,0,WAIT_MS)==0);
    struct dpl_ledger_snapshot s; uint64_t un[1],qn[1];
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_in_progress && !s.abort_complete);
    CHECK(s.publishing_in_flight==1 && s.publishing_unknown==0);
    CHECK(s.U==1 && un[0]==1 && s.R==1 && s.next_publish==id);
    CHECK(qn[0]==0);                                   /* set_queue not yet reported */
    struct dpl_claim c; CHECK(dpl_ledger_claim_get(&l,id,&c)==DPL_OK);
    CHECK(c.state==DPL_CLAIM_PUBLISHING && c.token_held && c.in_flight);
    struct fp_stats st=fp_stats_get(&fp,0);
    CHECK(st.Q_n==1 && st.current_major==1 && st.committed_count==1);
    fp_gate_disarm(&fp,1);
    join_bounded(pub,"caseC callback"); join_bounded(abt,"caseC abort");
    CHECK(ab.rc==DPL_OK);
    CHECK(pa.rc==FAKE_OK);
    CHECK(pa.ledger_rc==DPL_OK);                       /* publish_committed accepted after fatal */
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
    CHECK(s.abort_owners==1 && s.abort_followers==0);
    CHECK(s.U==0 && un[0]==0 && s.R==0 && s.next_publish==s.next_claim);
    CHECK(s.publishing_in_flight==0 && s.publishing_unknown==0);
    CHECK(qn[0]==1);                                   /* committed Q retained */
    st=fp_stats_get(&fp,0);
    CHECK(st.Q_n==1 && st.current_major==1 && st.committed_count==1); /* no duplicate */
    CHECK(dpl_ledger_claim_get(&l,id,&c)!=DPL_OK);
    CHECK(fp_gate_ok(&fp));
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    CHECK(dpl_ledger_destroy(&l)==DPL_OK);
    fp_destroy(&fp);
}

/* Case D: abort after publish_committed, before notification. */
static void test_inflight_case_d(void){
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,8)==DPL_OK);
    struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
    CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
    CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);
    fp.Q_n[0]++; fp.current_major++; fp.committed_count++;
    CHECK(dpl_ledger_set_queue(&l,0,1)==DPL_OK);
    CHECK(dpl_ledger_publish_committed(&l,id)==DPL_OK);
    struct dpl_ledger_snapshot s; uint64_t un[1],qn[1];
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(!s.abort_complete && s.publishing_in_flight==0 && s.U==0 && s.R==1 && s.next_publish==id);
    struct dpl_claim c; CHECK(dpl_ledger_claim_get(&l,id,&c)==DPL_OK);
    CHECK(c.state==DPL_CLAIM_PUBLISHED && !c.token_held && !c.in_flight);
    CHECK(dpl_ledger_abort(&l)==DPL_OK);
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
    CHECK(s.U==0 && un[0]==0 && s.R==0 && s.next_publish==s.next_claim);
    CHECK(qn[0]==1 && fp.Q_n[0]==1);
    CHECK(dpl_ledger_notify_success(&l,id)==DPL_ERR_FATAL);
    CHECK(dpl_ledger_notify_failed(&l,id)!=DPL_OK);
    CHECK(fp.Q_n[0]==1 && fp.current_major==1 && fp.committed_count==1);
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    CHECK(dpl_ledger_destroy(&l)==DPL_OK);
    fp_destroy(&fp);
}

/* Case E: abort after notify_failed. */
static void test_inflight_case_e(void){
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,8)==DPL_OK);
    struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
    CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
    CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);
    fp.Q_n[0]++; fp.current_major++; fp.committed_count++;
    CHECK(dpl_ledger_set_queue(&l,0,1)==DPL_OK);
    CHECK(dpl_ledger_publish_committed(&l,id)==DPL_OK);
    CHECK(dpl_ledger_notify_failed(&l,id)==DPL_OK);
    struct dpl_ledger_snapshot s; uint64_t un[1],qn[1];
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.U==0 && s.R==1 && s.next_publish==id && qn[0]==1);
    struct dpl_claim c; CHECK(dpl_ledger_claim_get(&l,id,&c)==DPL_OK);
    CHECK(c.state==DPL_CLAIM_COMMITTED_ERROR && !c.token_held && !c.in_flight);
    CHECK(dpl_ledger_abort(&l)==DPL_OK);
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
    CHECK(s.abort_owners==1 && s.abort_followers==0);
    CHECK(s.U==0 && un[0]==0 && s.R==0 && s.next_publish==s.next_claim && qn[0]==1);
    CHECK(dpl_ledger_abort(&l)==DPL_OK);               /* idempotent; no second owner */
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.abort_owners==1 && s.abort_followers==0);
    CHECK(fp.Q_n[0]==1 && fp.current_major==1 && fp.committed_count==1);
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    CHECK(dpl_ledger_destroy(&l)==DPL_OK);
    fp_destroy(&fp);
}

/* Case F: abort races with notify_success on a PUBLISHED claim. */
struct abort_race_arg { struct dpl_ledger *l; int rc;
                        pthread_mutex_t *start_mu; pthread_cond_t *start_cv; int *start; };
static void *abort_race_thread(void *p) {
    struct abort_race_arg *a=p;
    pthread_mutex_lock(a->start_mu); while(!*a->start) pthread_cond_wait(a->start_cv,a->start_mu); pthread_mutex_unlock(a->start_mu);
    a->rc=dpl_ledger_abort(a->l);
    return NULL;
}

static void test_inflight_case_f(void){
    enum { F_ITERS=200 };
    unsigned long notify_wins=0, abort_wins=0;
    for(int iter=0; iter<F_ITERS; iter++) {
        struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,8)==DPL_OK);
        struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
        uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
        CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
        CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
        CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);
        fp.Q_n[0]++; fp.current_major++; fp.committed_count++;
        CHECK(dpl_ledger_set_queue(&l,0,1)==DPL_OK);
        CHECK(dpl_ledger_publish_committed(&l,id)==DPL_OK);

        pthread_mutex_t start_mu=PTHREAD_MUTEX_INITIALIZER; pthread_cond_t start_cv=PTHREAD_COND_INITIALIZER; int start=0;
        struct term_race_arg na={.l=&l,.id=id,.success=1,.rc=-999,.start_mu=&start_mu,.start_cv=&start_cv,.start=&start};
        struct abort_race_arg aa={.l=&l,.rc=-999,.start_mu=&start_mu,.start_cv=&start_cv,.start=&start};
        pthread_t tn,ta;
        CHECK(pthread_create(&tn,NULL,term_race_thread,&na)==0);
        CHECK(pthread_create(&ta,NULL,abort_race_thread,&aa)==0);
        pthread_mutex_lock(&start_mu); start=1; pthread_cond_broadcast(&start_cv); pthread_mutex_unlock(&start_mu);
        join_bounded(tn,"caseF notify"); join_bounded(ta,"caseF abort");
        pthread_mutex_destroy(&start_mu); pthread_cond_destroy(&start_cv);

        CHECK(aa.rc==DPL_OK);
        CHECK(na.rc==DPL_OK || na.rc==DPL_ERR_FATAL);
        struct dpl_ledger_snapshot s; uint64_t un[1],qn[1];
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
        CHECK(s.abort_owners==1);
        CHECK(s.U==0 && un[0]==0 && s.R==0 && s.next_publish==s.next_claim);
        CHECK(s.publishing_in_flight==0 && s.publishing_unknown==0);
        CHECK(qn[0]==1);
        CHECK(fp.Q_n[0]==1 && fp.current_major==1 && fp.committed_count==1);
        CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
        if (na.rc==DPL_OK) notify_wins++; else abort_wins++;
        CHECK(dpl_ledger_destroy(&l)==DPL_OK);
        fp_destroy(&fp);
    }
    CHECK(notify_wins+abort_wins==F_ITERS);
    printf("inflight-case-F: iters=%d notify_wins=%lu abort_wins=%lu\n",F_ITERS,notify_wins,abort_wins);
}

/* Unknown external outcome: the callback cannot prove commit or non-commit.
 * Abort must remain blocked until a later definite outcome is reported. */
struct unknown_arg { struct dpl_ledger *l; uint64_t id; int rc;
                     pthread_mutex_t *start_mu; pthread_cond_t *start_cv; int *start; };
static void *unknown_thread(void *p) {
    struct unknown_arg *a=p;
    pthread_mutex_lock(a->start_mu); while(!*a->start) pthread_cond_wait(a->start_cv,a->start_mu); pthread_mutex_unlock(a->start_mu);
    a->rc=dpl_ledger_publish_unknown(a->l,a->id);
    return NULL;
}

static void test_inflight_unknown_outcome(void){
    for (int variant=0; variant<2; variant++) {
        int resolve_committed = (variant==0);
        struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,8)==DPL_OK);
        struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
        uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
        CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
        CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
        CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);

        pthread_mutex_t start_mu=PTHREAD_MUTEX_INITIALIZER; pthread_cond_t start_cv=PTHREAD_COND_INITIALIZER; int start=0;
        struct unknown_arg ua={.l=&l,.id=id,.rc=-999,.start_mu=&start_mu,.start_cv=&start_cv,.start=&start};
        pthread_t tu; CHECK(pthread_create(&tu,NULL,unknown_thread,&ua)==0);
        pthread_mutex_lock(&start_mu); start=1; pthread_cond_broadcast(&start_cv); pthread_mutex_unlock(&start_mu);
        join_bounded(tu,"unknown report");
        pthread_mutex_destroy(&start_mu); pthread_cond_destroy(&start_cv);
        CHECK(ua.rc==DPL_OK);

        struct dpl_ledger_snapshot s; uint64_t un[1],qn[1];
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(!s.abort_in_progress && !s.abort_complete && s.fatal==0);
        CHECK(s.publishing_in_flight==1 && s.publishing_unknown==1);
        CHECK(s.U==1 && un[0]==1 && s.R==1 && s.next_publish==id);
        struct dpl_claim c; CHECK(dpl_ledger_claim_get(&l,id,&c)==DPL_OK);
        CHECK(c.state==DPL_CLAIM_PUBLISHING_UNKNOWN && c.token_held && c.in_flight);
        CHECK(dpl_ledger_publish_unknown(&l,id)!=DPL_OK);  /* exactly one unknown report */

        struct abort_arg ab={.l=&l,.rc=-999}; pthread_t abt;
        CHECK(pthread_create(&abt,NULL,abort_thread_fn,&ab)==0);
        CHECK(ledger_wait_state(&l,0,0,WAIT_MS)==0);
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.fatal && s.abort_in_progress && !s.abort_complete);
        CHECK(s.publishing_in_flight==1 && s.publishing_unknown==1);
        CHECK(dpl_ledger_destroy(&l)==DPL_ERR_BUSY);       /* unresolved outcome blocks destruction */
        CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);

        if (resolve_committed) {
            fp.Q_n[0]++; fp.current_major++; fp.committed_count++;
            CHECK(dpl_ledger_set_queue(&l,0,1)==DPL_OK);
            CHECK(dpl_ledger_publish_committed(&l,id)==DPL_OK);
        } else {
            CHECK(dpl_ledger_publish_fail(&l,id)==DPL_OK);
        }
        join_bounded(abt,"unknown abort");
        CHECK(ab.rc==DPL_OK);
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
        CHECK(s.abort_owners==1 && s.abort_followers==0);
        CHECK(s.U==0 && un[0]==0 && s.R==0 && s.next_publish==s.next_claim);
        CHECK(s.publishing_in_flight==0 && s.publishing_unknown==0);
        CHECK(qn[0]==(resolve_committed?1u:0u));
        CHECK(fp.Q_n[0]==(resolve_committed?1u:0u));
        CHECK(fp.current_major==(resolve_committed?1u:0u));
        CHECK(fp.committed_count==(resolve_committed?1u:0u));
        CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
        CHECK(dpl_ledger_destroy(&l)==DPL_OK);
        fp_destroy(&fp);
    }
}

/* Concurrent abort callers: exactly one owner drains; followers observe the same completion. */
static void test_concurrent_abort_ownership(void){
    struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,8,8)==DPL_OK);
    struct fake_publisher fp; CHECK(fp_init(&fp,1,8)==0);
    uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK);
    CHECK(dpl_ledger_materialize(&l,id)==DPL_OK);
    CHECK(dpl_ledger_set_queue(&l,0,0)==DPL_OK);
    CHECK(dpl_ledger_publish_begin(&l,id,0,0,8)==DPL_OK);
    fp_gate_arm(&fp,0);
    fp_set_fail_before_commit(&fp,1);
    struct fake_pub_thread_arg pa={.l=&l,.fp=&fp,.id=id,.node=0,.rc=-999,.ledger_rc=-999,.notify_rc=-999,.do_committed=0,.do_notify=0};
    pthread_t pub; CHECK(pthread_create(&pub,NULL,fake_pub_thread,&pa)==0);
    CHECK(fp_wait_flag(&fp,&fp.callback_started,1,"owner callback_started")==0);

    struct abort_arg a1={.l=&l,.rc=-999}; pthread_t t1;
    CHECK(pthread_create(&t1,NULL,abort_thread_fn,&a1)==0);
    CHECK(ledger_wait_state(&l,0,0,WAIT_MS)==0);       /* owner is waiting on in-flight */
    struct dpl_ledger_snapshot s; uint64_t un[1],qn[1];
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.abort_in_progress && !s.abort_complete && s.abort_owners==1 && s.abort_followers==0);

    struct abort_arg a2={.l=&l,.rc=-999}; pthread_t t2;
    CHECK(pthread_create(&t2,NULL,abort_thread_fn,&a2)==0);
    CHECK(ledger_wait_state(&l,2,1,WAIT_MS)==0);       /* second caller is a follower */
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.abort_in_progress && !s.abort_complete && s.abort_owners==1 && s.abort_followers>=1);
    CHECK(s.publishing_in_flight==1 && s.U==1 && un[0]==1 && s.R==1);
    struct dpl_claim c; CHECK(dpl_ledger_claim_get(&l,id,&c)==DPL_OK);
    CHECK(c.state==DPL_CLAIM_PUBLISHING && c.token_held && c.in_flight); /* follower did not drain */
    CHECK(dpl_ledger_destroy(&l)==DPL_ERR_BUSY);

    fp_gate_disarm(&fp,0);
    join_bounded(pub,"owner callback"); join_bounded(t1,"owner abort"); join_bounded(t2,"follower abort");
    CHECK(a1.rc==DPL_OK && a2.rc==DPL_OK);
    CHECK(pa.ledger_rc==DPL_OK);
    CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
    CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
    CHECK(s.abort_owners==1 && s.abort_followers>=1);
    CHECK(s.U==0 && un[0]==0 && s.R==0 && s.next_publish==s.next_claim);
    CHECK(s.publishing_in_flight==0 && s.publishing_unknown==0 && qn[0]==0);
    CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
    CHECK(dpl_ledger_destroy(&l)==DPL_OK);
    fp_destroy(&fp);
}

/* Bounded combined stress: multiple nodes, concurrent admissions, out-of-order
 * materialization, cancellation, descriptor pressure, callback gates, pre-commit
 * failure, successful commitment, post-commit notification failure, and abort
 * during an in-flight publication. Correctness only; not a benchmark. */
struct admit_stress_arg { struct dpl_ledger *l; unsigned node; int iters; uint64_t ids[4]; int n; int full; int bad; };
static void *admit_stress_thread(void *p) {
    struct admit_stress_arg *a=p;
    for (int i=0;i<a->iters;i++) {
        uint64_t id=0;
        int rc=dpl_ledger_admit(a->l,a->node,a->node,&id);
        if (rc==DPL_OK) { if (a->n<4) a->ids[a->n++]=id; }
        else if (rc==DPL_ERR_FULL) a->full++;
        else a->bad++;
    }
    return NULL;
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x=*(const uint64_t*)a, y=*(const uint64_t*)b;
    return (x>y)-(x<y);
}

static void test_inflight_abort_stress(void){
    enum { ITER=60, NODES=4, N=8, C=8, L=8, PER_NODE=2 };
    unsigned mode_counts[3]={0,0,0};
    for(int iter=0; iter<ITER; iter++){
        struct dpl_ledger l; CHECK(dpl_ledger_init(&l,NODES,L,C)==DPL_OK);
        struct fake_publisher fp; CHECK(fp_init(&fp,NODES,L)==0);

        /* concurrent admissions across logical nodes */
        pthread_t ath[NODES]; struct admit_stress_arg aa[NODES];
        for(unsigned n=0;n<NODES;n++){ aa[n]=(struct admit_stress_arg){.l=&l,.node=n,.iters=PER_NODE}; CHECK(pthread_create(&ath[n],NULL,admit_stress_thread,&aa[n])==0); }
        for(unsigned n=0;n<NODES;n++) join_bounded(ath[n],"stress admit");
        uint64_t ids[N]; int admitted=0;
        for(unsigned n=0;n<NODES;n++){
            CHECK(aa[n].bad==0);
            for(int i=0;i<aa[n].n;i++){ CHECK(admitted<N); ids[admitted++]=aa[n].ids[i]; }
        }
        CHECK(admitted==N);
        struct dpl_ledger_snapshot s; uint64_t un[NODES],qn[NODES];
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.R==C && s.U==N && s.next_claim==N);
        /* descriptor pressure: window is full */
        uint64_t extra=0;
        CHECK(dpl_ledger_admit(&l,0,0,&extra)==DPL_ERR_FULL);
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.next_claim==N && s.R==C && s.U==N);
        qsort(ids,(size_t)admitted,sizeof(ids[0]),cmp_u64);

        /* out-of-order materialization; leave the highest claim RESERVED */
        for(int i=admitted-2;i>=0;i-=2) CHECK(dpl_ledger_materialize(&l,ids[i])==DPL_OK);
        for(int i=0;i<admitted;i++){
            struct dpl_claim c;
            if (dpl_ledger_claim_get(&l,ids[i],&c)==DPL_OK && c.state==DPL_CLAIM_RESERVED && i!=admitted-1) {
                CHECK(dpl_ledger_materialize(&l,ids[i])==DPL_OK);
            }
        }
        /* cancellation releases tokens but retains descriptors */
        CHECK(dpl_ledger_cancel(&l,ids[admitted-2])==DPL_OK);
        CHECK(dpl_ledger_cancel(&l,ids[admitted-3])==DPL_OK);
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.R==C && s.U==N-2);

        /* the earliest claim is the only legal publication */
        struct dpl_claim pubc; CHECK(dpl_ledger_claim_get(&l,ids[0],&pubc)==DPL_OK);
        CHECK(pubc.state==DPL_CLAIM_MATERIALIZED);
        unsigned pub_node=pubc.node;
        CHECK(dpl_ledger_set_queue(&l,pub_node,0)==DPL_OK);
        CHECK(dpl_ledger_publish_begin(&l,ids[0],pub_node,0,L)==DPL_OK);

        int mode=(int)(iter%3); mode_counts[mode]++;
        if (mode==0) { fp_gate_arm(&fp,0); fp_set_fail_before_commit(&fp,1); }
        else { fp_gate_arm(&fp,1); if (mode==2) fp_set_fail_post_commit(&fp,1); }
        struct fake_pub_thread_arg pa={.l=&l,.fp=&fp,.id=ids[0],.node=pub_node,.rc=-999,.ledger_rc=-999,.notify_rc=-999,.do_committed=(mode!=0),.do_notify=(mode!=0)};
        pthread_t pub; CHECK(pthread_create(&pub,NULL,fake_pub_thread,&pa)==0);
        if (mode==0) CHECK(fp_wait_flag(&fp,&fp.callback_started,1,"stress callback_started")==0);
        else CHECK(fp_wait_flag(&fp,&fp.external_committed,1,"stress external_committed")==0);

        /* abort while the callback is gated and the obligation is in flight */
        struct abort_arg ab={.l=&l,.rc=-999}; pthread_t abt;
        CHECK(pthread_create(&abt,NULL,abort_thread_fn,&ab)==0);
        CHECK(ledger_wait_state(&l,0,0,WAIT_MS)==0);
        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.fatal && s.abort_in_progress && !s.abort_complete);
        CHECK(s.publishing_in_flight==1 && s.publishing_unknown==0);
        CHECK(s.U>=1 && s.R>=1);
        struct dpl_claim c; CHECK(dpl_ledger_claim_get(&l,ids[0],&c)==DPL_OK);
        CHECK(c.state==DPL_CLAIM_PUBLISHING && c.token_held && c.in_flight);

        if (mode==0) fp_gate_disarm(&fp,0); else fp_gate_disarm(&fp,1);
        join_bounded(pub,"stress callback"); join_bounded(abt,"stress abort");
        CHECK(ab.rc==DPL_OK);
        CHECK(pa.rc==(mode==0?FAKE_PRE_COMMIT_ERROR:(mode==1?FAKE_OK:FAKE_POST_COMMIT_ERROR)));
        CHECK(pa.ledger_rc==DPL_OK);
        if (mode!=0) CHECK(pa.notify_rc==DPL_OK || pa.notify_rc==DPL_ERR_FATAL || pa.notify_rc==DPL_ERR_INVALID);

        CHECK(dpl_ledger_snapshot(&l,&s,un,qn)==DPL_OK);
        CHECK(s.fatal && s.abort_complete && !s.abort_in_progress && s.abort_result==DPL_OK);
        CHECK(s.U==0 && s.R==0 && s.next_publish==s.next_claim);
        CHECK(s.publishing_in_flight==0 && s.publishing_unknown==0);
        struct fp_stats st=fp_stats_get(&fp,pub_node);
        if (mode==0) { CHECK(st.Q_n==0 && st.current_major==0 && st.committed_count==0); CHECK(qn[pub_node]==0); }
        else { CHECK(st.Q_n==1 && st.current_major==1 && st.committed_count==1); CHECK(qn[pub_node]==1); }
        CHECK(fp_gate_ok(&fp));
        CHECK(dpl_ledger_check_invariants(&l)==DPL_OK);
        CHECK(dpl_ledger_destroy(&l)==DPL_OK);
        fp_destroy(&fp);
    }
    CHECK(mode_counts[0]+mode_counts[1]+mode_counts[2]==ITER);
    printf("inflight-abort-stress: iters=%d precommit=%u success=%u postcommit=%u\n",
           ITER,mode_counts[0],mode_counts[1],mode_counts[2]);
}

int main(void){
    setvbuf(stdout,NULL,_IONBF,0);
    signal(SIGALRM,on_alarm);
    alarm(120);

    test_banner("successful publication");                 test_successful_publication();
    test_banner("failure before commit");                  test_failure_before_commit();
    test_banner("failure after commit");                   test_failure_after_commit();
    test_banner("external queue accounting");              test_external_queue_accounting();
    test_banner("descriptor pressure/ordered cancel");     test_descriptor_pressure_ordered_cancellation();
    test_banner("metadata lifetime");                      test_metadata_lifetime();
    test_banner("fatal shutdown");                         test_fatal_shutdown();
    test_banner("post-commit failure adversarial");        test_post_commit_failure_adversarial();
    test_banner("precommit retry control");                test_precommit_retry_control();
    test_banner("notification terminal race");             test_notification_terminal_race();
    test_banner("case A: abort before publication");       test_inflight_case_a();
    test_banner("case B: abort before external commit");   test_inflight_case_b();
    test_banner("case C: abort after external commit");    test_inflight_case_c();
    test_banner("case D: abort after publish_committed");  test_inflight_case_d();
    test_banner("case E: abort after notify_failed");      test_inflight_case_e();
    test_banner("case F: abort vs notify_success");        test_inflight_case_f();
    test_banner("unknown external outcome");               test_inflight_unknown_outcome();
    test_banner("concurrent abort ownership");             test_concurrent_abort_ownership();
    test_banner("bounded combined stress");                test_inflight_abort_stress();

    alarm(0);
    if(fails==0){ printf("OK fake-publisher conformance passed\n"); return 0; }
    fprintf(stderr,"%d failures\n",fails); return 1;
}
