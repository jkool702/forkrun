/* Isolated bounded reservation ledger. No production integration. */
#include "dpl_reservation_ledger.h"
#include <stdlib.h>
#include <string.h>

static int lock(struct dpl_ledger *l) { return pthread_mutex_lock(&l->mu)==0 ? DPL_OK : DPL_ERR_LOCK; }
static int unlock(struct dpl_ledger *l) { return pthread_mutex_unlock(&l->mu)==0 ? DPL_OK : DPL_ERR_LOCK; }

/* fatal is read lock-free by is_fatal; use one atomic access discipline everywhere. */
static void fatal_latch(struct dpl_ledger *l) { __atomic_store_n(&l->fatal,1,__ATOMIC_SEQ_CST); }
static int fatal_is_set(const struct dpl_ledger *l) { return __atomic_load_n(&l->fatal,__ATOMIC_SEQ_CST); }

static struct dpl_claim *slot(struct dpl_ledger *l, uint64_t id) {
    uint64_t idx = (l->slot_mask != 0) ? (id & l->slot_mask) : (id % l->C_claims);
    return &l->claims[idx];
}

int dpl_ledger_init(struct dpl_ledger *l, unsigned num_nodes, unsigned L_max, uint64_t C_claims) {
    if (!l || num_nodes==0 || num_nodes>DPL_LEDGER_MAX_NODES || L_max==0 || C_claims==0) return DPL_ERR_INVALID;
    /* checked global_U_max = num_nodes * L_max; no unrelated constant; no P */
    if ((uint64_t)num_nodes * (uint64_t)L_max > UINT64_MAX) return DPL_ERR_OVERFLOW;
    memset(l, 0, sizeof(*l));
    l->num_nodes=num_nodes; l->L_max=L_max; l->L=L_max; l->C_claims=C_claims;
    l->global_U_max=(uint64_t)num_nodes*(uint64_t)L_max;
    l->slot_mask=((C_claims & (C_claims-1))==0) ? (C_claims-1) : 0;
    l->U_n=calloc(num_nodes,sizeof(uint64_t));
    l->Q_n=calloc(num_nodes,sizeof(uint64_t));
    l->claims=calloc((size_t)C_claims,sizeof(struct dpl_claim));
    if (!l->U_n || !l->Q_n || !l->claims) { free(l->U_n); free(l->Q_n); free(l->claims); memset(l,0,sizeof(*l)); return DPL_ERR_NOMEM; }
    for (uint64_t i=0;i<C_claims;i++){ l->claims[i].state=DPL_CLAIM_FREE; l->claims[i].id=0; l->claims[i].token_held=0; l->claims[i].in_flight=0; }
    if (pthread_mutex_init(&l->mu,NULL)!=0){ free(l->U_n);free(l->Q_n);free(l->claims);memset(l,0,sizeof(*l)); return DPL_ERR_LOCK; }
    if (pthread_cond_init(&l->cv_publishing,NULL)!=0){ pthread_mutex_destroy(&l->mu); free(l->U_n);free(l->Q_n);free(l->claims);memset(l,0,sizeof(*l)); return DPL_ERR_LOCK; }
    if (pthread_cond_init(&l->cv_abort,NULL)!=0){ pthread_cond_destroy(&l->cv_publishing); pthread_mutex_destroy(&l->mu); free(l->U_n);free(l->Q_n);free(l->claims);memset(l,0,sizeof(*l)); return DPL_ERR_LOCK; }
    return DPL_OK;
}

int dpl_ledger_destroy(struct dpl_ledger *l) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l); if (rc) return rc;
    /* a live callback, an abort owner, or a failed (undrained) abort means the
     * caller has not quiesced */
    if (l->publishing_in_flight>0 || l->abort_in_progress ||
        (l->abort_complete && l->abort_result!=DPL_OK)) { unlock(l); return DPL_ERR_BUSY; }
    unlock(l);
    /* caller must quiesce+join all other threads; no concurrent ledger API use */
    free(l->U_n); free(l->Q_n); free(l->claims);
    pthread_cond_destroy(&l->cv_publishing);
    pthread_cond_destroy(&l->cv_abort);
    pthread_mutex_destroy(&l->mu);
    l->U_n=NULL; l->Q_n=NULL; l->claims=NULL;
    return DPL_OK;
}

int dpl_ledger_admit(struct dpl_ledger *l, unsigned node, unsigned executor_node, uint64_t *out_id) {
    if (!l || !out_id || node>=l->num_nodes || executor_node>=l->num_nodes) return DPL_ERR_INVALID;
    if (fatal_is_set(l)) return DPL_ERR_FATAL;
    if (node != executor_node) return DPL_ERR_INVALID; /* no cross-node claim execution */
    int rc=lock(l); if (rc) return rc;
    /* single serialized admission transaction; no FAA id before all checks */
    if (fatal_is_set(l)) { unlock(l); return DPL_ERR_FATAL; }
    if (l->R >= l->C_claims) { unlock(l); return DPL_ERR_FULL; }                    /* R<C_claims */
    uint64_t q=l->Q_n[node], u=l->U_n[node], L=l->L;
    /* Q_n + U_n checked; admission Q_n+U_n < L */
    if (q > UINT64_MAX - u) { unlock(l); return DPL_ERR_OVERFLOW; }
    if (q + u >= L) { unlock(l); return DPL_ERR_FULL; }
    /* global reservation bound U < num_nodes*L_max; no P; no unrelated constant */
    if (l->U >= l->global_U_max) { unlock(l); return DPL_ERR_FULL; }
    if (l->U >= UINT64_MAX) { unlock(l); return DPL_ERR_OVERFLOW; }                 /* checked; can't inc */
    if (l->R >= UINT64_MAX) { unlock(l); return DPL_ERR_OVERFLOW; }
    if (l->next_claim == UINT64_MAX) { unlock(l); return DPL_ERR_OVERFLOW; }         /* id overflow; no consume */
    if (l->next_claim != l->next_publish + l->R) { unlock(l); return DPL_ERR_INVALID; } /* invariant guard */
    if (l->next_publish + l->R < l->next_publish) { unlock(l); return DPL_ERR_OVERFLOW; }
    /* slot must not be active before FAA; R<C ensures recycling ordered; verify */
    struct dpl_claim *s=slot(l,l->next_claim);
    if (s->state!=DPL_CLAIM_FREE && s->state!=DPL_CLAIM_RESOLVED) { unlock(l); return DPL_ERR_FULL; }
    /* acquire global + per-node tokens; then allocate FAA id; then init descriptor */
    l->U++; l->U_n[node]++; l->R++;
    uint64_t id=__atomic_fetch_add(&l->next_claim,1,__ATOMIC_SEQ_CST); /* FAA after admission */
    s->id=id; s->node=node; s->state=DPL_CLAIM_RESERVED; s->token_held=1;
    *out_id=id;
    int u_rc=unlock(l); return u_rc;
}

int dpl_ledger_set_queue(struct dpl_ledger *l, unsigned node, uint64_t Q_n) {
    if (!l || node>=l->num_nodes) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    l->Q_n[node]=Q_n;
    return unlock(l);
}
int dpl_ledger_set_limit(struct dpl_ledger *l, unsigned L) {
    if (!l || L==0 || L>l->L_max) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    l->L=L; /* no invalidation */
    return unlock(l);
}

int dpl_ledger_materialize(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || s->state!=DPL_CLAIM_RESERVED) { unlock(l); return DPL_ERR_INVALID; }
    s->state=DPL_CLAIM_MATERIALIZED; /* no U/U_n change */
    return unlock(l);
}

int dpl_ledger_cancel(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    if (fatal_is_set(l)) { unlock(l); return DPL_ERR_FATAL; }
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || !s->token_held ||
        (s->state!=DPL_CLAIM_RESERVED && s->state!=DPL_CLAIM_MATERIALIZED)) { unlock(l); return DPL_ERR_INVALID; }
    /* release exactly once; keep ordered-resolution slot (R) until next_publish reaches id */
    s->token_held=0; s->state=DPL_CLAIM_CANCELLED;
    if (l->U==0 || l->U_n[s->node]==0) { unlock(l); return DPL_ERR_INVALID; }
    l->U--; l->U_n[s->node]--;
    return unlock(l);
}

int dpl_ledger_publish_begin(struct dpl_ledger *l, uint64_t id, unsigned node, uint64_t Q_n, unsigned L) {
    if (!l || node>=l->num_nodes) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    if (fatal_is_set(l)) { unlock(l); return DPL_ERR_FATAL; }
    if (id != l->next_publish) { unlock(l); return DPL_ERR_ORDER; }                 /* ordered */
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || s->state!=DPL_CLAIM_MATERIALIZED || !s->token_held || s->node!=node) { unlock(l); return DPL_ERR_INVALID; }
    /* `node` target recorded; caller Q_n/L; authoritative production check Q_n<L; NOT Q_n+U_n<L */
    if (Q_n >= L) { unlock(l); return DPL_ERR_BLOCKED; }
    s->state=DPL_CLAIM_PUBLISHING; s->in_flight=1; l->publishing_in_flight++; /* atomic register */
    return unlock(l);              /* NOT holding global lock across external callback */
}

int dpl_ledger_publish_committed(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    /* allowed for genuine in-flight even if fatal latched; no NEW publication after fatal */
    struct dpl_claim *s=slot(l,id);
    if (s->id==id && s->state==DPL_CLAIM_COMMITTED_ERROR) { unlock(l); return DPL_ERR_FATAL; }
    if (s->id!=id || (s->state!=DPL_CLAIM_PUBLISHING && s->state!=DPL_CLAIM_PUBLISHING_UNKNOWN) ||
        !s->token_held || !s->in_flight || id!=l->next_publish) { unlock(l); return DPL_ERR_INVALID; }
    /* caller has already reflected external Q_n via dpl_ledger_set_queue (allowed in-flight after fatal); no auto-recovery unreported commit */
    if (l->U==0 || l->U_n[s->node]==0) { unlock(l); return DPL_ERR_INVALID; }
    int was_unknown = (s->state==DPL_CLAIM_PUBLISHING_UNKNOWN);
    /* irreversible; retire U+U_n once at commit; external Q_n not reversed; current_major/P not touched */
    l->U--; l->U_n[s->node]--; s->token_held=0; s->state=DPL_CLAIM_PUBLISHED;
    s->in_flight=0;
    if (l->publishing_in_flight>0) l->publishing_in_flight--;      /* exactly-once outcome */
    if (was_unknown && l->publishing_unknown>0) l->publishing_unknown--;
    pthread_cond_broadcast(&l->cv_publishing);                      /* wake abort */
    return unlock(l);                                               /* ordered advance deferred to notify */
}

int dpl_ledger_notify_success(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    if (fatal_is_set(l)) { unlock(l); return DPL_ERR_FATAL; }
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || s->state!=DPL_CLAIM_PUBLISHED || s->token_held || id!=l->next_publish) { unlock(l); return DPL_ERR_INVALID; }
    if (l->R==0) { unlock(l); return DPL_ERR_INVALID; }
    s->state=DPL_CLAIM_FREE; s->id=0; s->node=0; s->token_held=0; s->in_flight=0;
    l->R--; l->next_publish++;                                                     /* no production major */
    return unlock(l);
}

int dpl_ledger_notify_failed(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || s->state!=DPL_CLAIM_PUBLISHED || s->token_held || id!=l->next_publish) { unlock(l); return DPL_ERR_INVALID; }
    s->state=DPL_CLAIM_COMMITTED_ERROR;                                            /* terminal; cannot retry; cannot reverse Q_n */
    fatal_latch(l);                                                                /* no later claim begins publication */
    return unlock(l);                                                              /* ordered resolution requires dpl_ledger_abort */
}

int dpl_ledger_publish_success(struct dpl_ledger *l, uint64_t id) {
    /* backwards shorthand; external Q_n must already be reflected via set_queue */
    int rc=dpl_ledger_publish_committed(l,id); if (rc!=DPL_OK) return rc; return dpl_ledger_notify_success(l,id);
}

int dpl_ledger_publish_fail(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    /* PRE-COMMIT ONLY if DEFINITELY NOT COMMITTED. genuine in-flight allowed after fatal; no retry after fatal. */
    struct dpl_claim *s=slot(l,id);
    if (s->id==id && (s->state==DPL_CLAIM_PUBLISHED || s->state==DPL_CLAIM_COMMITTED_ERROR)) { unlock(l); return DPL_ERR_FATAL; }
    if (s->id!=id || (s->state!=DPL_CLAIM_PUBLISHING && s->state!=DPL_CLAIM_PUBLISHING_UNKNOWN) ||
        !s->token_held || !s->in_flight || id!=l->next_publish) { unlock(l); return DPL_ERR_INVALID; }
    int was_unknown = (s->state==DPL_CLAIM_PUBLISHING_UNKNOWN);
    s->state=DPL_CLAIM_MATERIALIZED; s->in_flight=0;
    if (l->publishing_in_flight>0) l->publishing_in_flight--;
    if (was_unknown && l->publishing_unknown>0) l->publishing_unknown--;
    pthread_cond_broadcast(&l->cv_publishing);                                      /* wake abort */
    return unlock(l);                /* tokens retained until abort cancels; no external commit guaranteed */
}

int dpl_ledger_publish_unknown(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    /* genuine in-flight outcome report; allowed after fatal. Exactly once. */
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || s->state!=DPL_CLAIM_PUBLISHING ||
        !s->token_held || !s->in_flight || id!=l->next_publish) { unlock(l); return DPL_ERR_INVALID; }
    s->state=DPL_CLAIM_PUBLISHING_UNKNOWN;
    l->publishing_unknown++;
    /* the obligation remains unresolved: do not wake abort */
    return unlock(l);
}

int dpl_ledger_abort(struct dpl_ledger *l) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l); if (rc) return rc;
    fatal_latch(l);                                                                  /* C1: close admission + new publication */
    if (l->abort_complete) {                                                         /* same completion for every caller */
        int result=l->abort_result;
        int u_rc=unlock(l);
        return u_rc ? u_rc : result;
    }
    if (l->abort_in_progress) {
        l->abort_followers++;                                                        /* C3: do not drain twice */
        while (!l->abort_complete) {
            if (pthread_cond_wait(&l->cv_abort,&l->mu)!=0) { unlock(l); return DPL_ERR_LOCK; }
        }
        /* followers return the owner's outcome, never a false success */
        { int result=l->abort_result; int u_rc=unlock(l); return u_rc ? u_rc : result; }
    }
    l->abort_owners++;
    l->abort_in_progress=1;
    /* C2: every already-registered obligation reports a definite outcome. UNKNOWN
     * keeps publishing_in_flight>0, so abort cannot return while it is unresolved. */
    while (l->publishing_in_flight>0) {
        if (pthread_cond_wait(&l->cv_publishing,&l->mu)!=0) {
            l->abort_result=DPL_ERR_LOCK;
            l->abort_in_progress=0;
            l->abort_complete=1;
            pthread_cond_broadcast(&l->cv_abort);
            unlock(l);
            return DPL_ERR_LOCK;
        }
    }
    /* C3: reconcile admitted work exactly once. No PUBLISHING/UNKNOWN can remain. */
    int inconsistent=0;
    for (uint64_t i=0;i<l->C_claims;i++) {
        struct dpl_claim *s=&l->claims[i];
        if (s->state==DPL_CLAIM_FREE || s->state==DPL_CLAIM_RESOLVED) continue;
        if (s->state==DPL_CLAIM_PUBLISHING || s->state==DPL_CLAIM_PUBLISHING_UNKNOWN || s->in_flight) {
            inconsistent=1; break;
        }
        if (s->token_held) { /* uncommitted only; committed token_held=0; released once here */
            if (l->U==0 || s->node>=l->num_nodes || l->U_n[s->node]==0) { inconsistent=1; break; }
            l->U--; l->U_n[s->node]--;
            s->token_held=0;
        }
        /* do not reverse external Q_n for PUBLISHED/COMMITTED_ERROR; no double release */
        s->state=DPL_CLAIM_FREE; s->id=0; s->node=0; s->in_flight=0;
    }
    if (inconsistent) {
        /* the state violated an invariant; record the failure and wake followers
         * with that result rather than letting them re-wait forever */
        l->abort_result=DPL_ERR_INVALID;
        l->abort_in_progress=0;
        l->abort_complete=1;
        pthread_cond_broadcast(&l->cv_abort);
        unlock(l);
        return DPL_ERR_INVALID;
    }
    l->U=0; for (unsigned n=0;n<l->num_nodes;n++) l->U_n[n]=0;                       /* committed Q external; no reverse */
    l->R=0; l->next_publish=l->next_claim;                                          /* ordered drain; no publish after fatal */
    l->publishing_in_flight=0; l->publishing_unknown=0;
    l->abort_in_progress=0;
    l->abort_result=DPL_OK;
    l->abort_complete=1;                                                            /* finalize only after C1-C3 */
    pthread_cond_broadcast(&l->cv_publishing);
    pthread_cond_broadcast(&l->cv_abort);
    return unlock(l);
}

int dpl_ledger_is_fatal(const struct dpl_ledger *l) { return l ? fatal_is_set(l) : 1; }

int dpl_ledger_resolve_cancelled(struct dpl_ledger *l, uint64_t id) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    if (fatal_is_set(l)) { unlock(l); return DPL_ERR_FATAL; }
    if (id != l->next_publish) { unlock(l); return DPL_ERR_ORDER; }                 /* cannot skip earlier */
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || s->state!=DPL_CLAIM_CANCELLED || s->token_held) { unlock(l); return DPL_ERR_INVALID; }
    /* no production major; no U release here (released at cancellation); recycle ordered */
    s->state=DPL_CLAIM_FREE; s->id=0; s->node=0; s->token_held=0; s->in_flight=0;
    if (l->R==0) { unlock(l); return DPL_ERR_INVALID; }
    l->R--; l->next_publish++;
    return unlock(l);
}

int dpl_ledger_check_invariants(struct dpl_ledger *l) {
    if (!l) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    uint64_t sum=0;
    for (unsigned n=0;n<l->num_nodes;n++){ sum += l->U_n[n]; }
    int ok = sum==l->U && l->next_publish<=l->next_claim &&
             l->next_claim==l->next_publish+l->R &&
             l->R<=l->C_claims && l->U<=l->global_U_max;
    uint64_t active=0, tokens=0, publishing=0, unknown=0, in_flight=0;
    for (uint64_t i=0;i<l->C_claims;i++){
        struct dpl_claim *s=&l->claims[i];
        int is_active = (s->state!=DPL_CLAIM_FREE && s->state!=DPL_CLAIM_RESOLVED);
        if (is_active) active++;
        if (s->token_held) { tokens++; if (!is_active) ok=0; }
        if (s->in_flight) in_flight++;
        switch (s->state) {
        case DPL_CLAIM_RESERVED:
        case DPL_CLAIM_MATERIALIZED:
            if (!s->token_held || s->in_flight) ok=0;
            break;
        case DPL_CLAIM_CANCELLED:
        case DPL_CLAIM_PUBLISHED:
        case DPL_CLAIM_COMMITTED_ERROR:
            if (s->token_held || s->in_flight) ok=0;
            break;
        case DPL_CLAIM_PUBLISHING:
            if (!s->token_held || !s->in_flight) ok=0;
            publishing++;
            break;
        case DPL_CLAIM_PUBLISHING_UNKNOWN:
            if (!s->token_held || !s->in_flight) ok=0;
            publishing++; unknown++;
            break;
        case DPL_CLAIM_FREE:
        case DPL_CLAIM_RESOLVED:
            if (s->token_held || s->in_flight) ok=0;
            break;
        default:
            ok=0;
            break;
        }
    }
    ok = ok && active==l->R;
    ok = ok && in_flight==l->publishing_in_flight;      /* in-flight == callback PUBLISHING/UNKNOWN */
    ok = ok && publishing==l->publishing_in_flight;
    ok = ok && unknown==l->publishing_unknown;
    ok = ok && tokens==l->U;                            /* one token per admitted-unpublished claim */
    ok = ok && (!l->abort_in_progress || fatal_is_set(l));
    ok = ok && !(l->abort_in_progress && l->abort_complete);
    ok = ok && (!l->abort_complete ||
                (fatal_is_set(l) && l->publishing_in_flight==0 &&
                 l->publishing_unknown==0 && l->U==0 && l->R==0 &&
                 l->next_publish==l->next_claim));
    int u_rc=unlock(l);
    if (!ok) return DPL_ERR_INVALID;
    return u_rc;
}

int dpl_ledger_snapshot(struct dpl_ledger *l, struct dpl_ledger_snapshot *out, uint64_t *U_n_buf, uint64_t *Q_n_buf) {
    if (!l || !out) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    memset(out,0,sizeof(*out));
    out->next_claim=l->next_claim; out->next_publish=l->next_publish; out->U=l->U; out->R=l->R;
    out->num_nodes=l->num_nodes; out->L=l->L; out->L_max=l->L_max; out->C_claims=l->C_claims; out->global_U_max=l->global_U_max;
    out->fatal=fatal_is_set(l);
    out->publishing_in_flight=l->publishing_in_flight;
    out->publishing_unknown=l->publishing_unknown;
    out->abort_in_progress=l->abort_in_progress;
    out->abort_complete=l->abort_complete;
    out->abort_result=l->abort_result;
    out->abort_owners=l->abort_owners;
    out->abort_followers=l->abort_followers;
    out->U_n=U_n_buf; out->Q_n=Q_n_buf;
    if (U_n_buf) memcpy(U_n_buf,l->U_n,l->num_nodes*sizeof(uint64_t));
    if (Q_n_buf) memcpy(Q_n_buf,l->Q_n,l->num_nodes*sizeof(uint64_t));
    return unlock(l);
}

int dpl_ledger_claim_get(struct dpl_ledger *l, uint64_t id, struct dpl_claim *out) {
    if (!l || !out) return DPL_ERR_INVALID;
    int rc=lock(l);
    if (rc) return rc;
    struct dpl_claim *s=slot(l,id);
    if (s->id!=id || s->state==DPL_CLAIM_FREE || s->state==DPL_CLAIM_RESOLVED) { unlock(l); return DPL_ERR_INVALID; }
    *out=*s;
    return unlock(l);
}
