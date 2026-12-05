/* dpl_reservation_ledger.h — ISOLATED bounded reservation ledger (DPL).
 * NOT included by forkrun_ring.c; NOT called by distributed_pwrite_lazy.c.
 * No memfd/NUMA/pwrite/eventfd/ring/scanner/reclamation/production integration.
 */
#ifndef DPL_RESERVATION_LEDGER_H
#define DPL_RESERVATION_LEDGER_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DPL_LEDGER_MAX_NODES 4096u

enum dpl_claim_state {
    DPL_CLAIM_FREE = 0,      /* slot not allocated / recycled */
    DPL_CLAIM_RESERVED,      /* admitted, U+U_n held, not materialized */
    DPL_CLAIM_MATERIALIZED,  /* materialized; U+U_n still held */
    DPL_CLAIM_CANCELLED,     /* U+U_n released; ordered resolution pending */
    DPL_CLAIM_PUBLISHING,    /* external callback active; U+U_n retained */
    DPL_CLAIM_PUBLISHING_UNKNOWN, /* callback cannot prove commit/non-commit;
                                     outcome unresolved; U+U_n and descriptor retained */
    DPL_CLAIM_PUBLISHED,     /* irreversible external commit; token retired; awaiting notification */
    DPL_CLAIM_COMMITTED_ERROR,/* post-commit error; terminal fatal; cannot retry; cannot reverse Q_n */
    DPL_CLAIM_RESOLVED       /* ordered-resolved; recycled; not active */
};

enum dpl_ledger_rc {
    DPL_OK = 0,
    DPL_ERR_INVALID = -1,    /* invalid node/state/args */
    DPL_ERR_ORDER = -2,      /* not current ordered next_publish */
    DPL_ERR_FULL = -3,       /* R>=C / per-node / global capacity */
    DPL_ERR_BLOCKED = -4,    /* Q_n>=L for publication */
    DPL_ERR_OVERFLOW = -5,   /* checked arithmetic / claim-id overflow */
    DPL_ERR_NOMEM = -6,
    DPL_ERR_LOCK = -7,
    DPL_ERR_FATAL = -8,
    DPL_ERR_BUSY = -9
};

struct dpl_claim {
    uint64_t id;
    unsigned node;                 /* target==executor */
    enum dpl_claim_state state;
    int token_held;                /* exactly once */
    int in_flight;                 /* unresolved publication obligation (PUBLISHING or UNKNOWN) */
};

struct dpl_ledger_snapshot {
    uint64_t next_claim, next_publish;
    uint64_t U, R;
    uint64_t *U_n;                 /* caller buffer num_nodes */
    uint64_t *Q_n;                 /* caller buffer num_nodes */
    unsigned num_nodes;
    unsigned L, L_max;
    uint64_t C_claims, global_U_max;
    int fatal;
    unsigned publishing_in_flight; /* unresolved publication obligations */
    unsigned publishing_unknown;   /* subset of in-flight whose outcome is UNKNOWN */
    int abort_in_progress;         /* exactly one cleanup owner */
    int abort_complete;            /* cleanup owner finished; every caller observes this */
    int abort_result;              /* owner's result; followers return the same value */
    uint64_t abort_owners;         /* diagnostic: callers that became the owner */
    uint64_t abort_followers;      /* diagnostic: callers that waited for the owner */
};

struct dpl_ledger {
    pthread_mutex_t mu;            /* serializes admission/cancel/publish state */
    unsigned num_nodes;
    unsigned L_max;
    unsigned L;                    /* live per-node limit; dynamic */
    uint64_t C_claims;             /* fixed claim-descriptor window */
    uint64_t global_U_max;         /* = num_nodes * L_max; U bound; P excluded */
    uint64_t next_claim;           /* FAA id; under mu; never decremented */
    uint64_t next_publish;         /* ordered; next_claim order; <=next_claim */
    uint64_t U;                    /* live admitted unpublished; ==sum U_n */
    int fatal;                         /* latched terminal; blocks admission + NEW publication */
    unsigned publishing_in_flight;    /* unresolved publication obligations; abort waits */
    unsigned publishing_unknown;      /* in-flight obligations whose outcome is UNKNOWN */
    int abort_in_progress;            /* one cleanup owner is draining */
    int abort_complete;               /* drain finished; all abort callers observe it */
    int abort_result;                 /* DPL_OK only if the drain completed; followers reuse it */
    uint64_t abort_owners;            /* diagnostic */
    uint64_t abort_followers;         /* diagnostic */
    pthread_cond_t cv_publishing;     /* signaled when an in-flight outcome is reported */
    pthread_cond_t cv_abort;          /* signaled when the abort owner completes */
    uint64_t R;                    /* allocated unresolved; ==next_claim-next_publish */
    uint64_t *U_n;
    uint64_t *Q_n;                 /* externally supplied production queue occupancy */
    struct dpl_claim *claims;      /* C_claims slots */
    uint64_t slot_mask;            /* C_claims-1 if power2 else 0 */
};

int  dpl_ledger_init(struct dpl_ledger *l, unsigned num_nodes,
                     unsigned L_max, uint64_t C_claims);
int  dpl_ledger_destroy(struct dpl_ledger *l); /* DPL_ERR_BUSY if in-flight, abort in progress,
                                                  or a failed abort left state undrained;
                                                  caller must quiesce+join all API users */

/* `node` target == `executor_node`; no cross-node. Single serialized transaction.
 * Validates node, R<C, Q_n+U_n<L, global U<global_U_max, checked arithmetic,
 * then token, then FAA id, then descriptor-init. Failed admission no leak/no id. */
int  dpl_ledger_admit(struct dpl_ledger *l, unsigned node, unsigned executor_node,
                      uint64_t *out_id);

/* external production queue occupancy Q_n (not ledger U_n); dynamic. */
int  dpl_ledger_set_queue(struct dpl_ledger *l, unsigned node, uint64_t Q_n);
int  dpl_ledger_set_limit(struct dpl_ledger *l, unsigned L); /* no invalidation */

int  dpl_ledger_materialize(struct dpl_ledger *l, uint64_t id); /* no U change */
int  dpl_ledger_cancel(struct dpl_ledger *l, uint64_t id);      /* release once */

/* ordered publication two-phase. `publish_begin` ordered next_publish; only
 * MATERIALIZED; authoritative Q_n<L; NOT Q_n+U_n<L. No U retire before success.
 * Do NOT hold global lock across external callback. */
int  dpl_ledger_publish_begin(struct dpl_ledger *l, uint64_t id, unsigned node,
                              uint64_t Q_n, unsigned L);
/* irreversible external commit. Caller must have reflected external Q_n via
 * dpl_ledger_set_queue BEFORE calling. Retires U+U_n once. PUBLISHED. No retry.
 * current_major/P/Q_n NOT owned by ledger. After external commit occurs but
 * caller fails to call this = caller-contract violation; cannot auto-recover. */
int  dpl_ledger_publish_committed(struct dpl_ledger *l, uint64_t id);
int  dpl_ledger_notify_success(struct dpl_ledger *l, uint64_t id); /* PUBLISHED->RESOLVED; ordered; R-- */
int  dpl_ledger_notify_failed(struct dpl_ledger *l, uint64_t id);  /* PUBLISHED->COMMITTED_ERROR; fatal; retain Q; no reverse; R */
int  dpl_ledger_publish_success(struct dpl_ledger *l, uint64_t id);/* shorthand committed+notify_success; Q already set */
/* pre-commit ONLY if DEFINITELY NOT COMMITTED; works for genuine in-flight even after fatal;
 * PUBLISHING/UNKNOWN->MATERIALIZED; retain U+U_n until abort cancels; no retry after fatal;
 * after commit rejected. */
int  dpl_ledger_publish_fail(struct dpl_ledger *l, uint64_t id);
/* UNKNOWN external outcome: the callback cannot prove commit or non-commit.
 * PUBLISHING->PUBLISHING_UNKNOWN; retains U+U_n and the in-flight obligation.
 * Abort does NOT return while this is unresolved. A later publish_committed or
 * publish_fail (same claim, exactly once) resolves it. Allowed after fatal for a
 * genuine in-flight callback; not allowed after commit/fail. */
int  dpl_ledger_publish_unknown(struct dpl_ledger *l, uint64_t id);
/* fatal shutdown: latch fatal; block new admissions/publication; wait for every
 * registered publication obligation (including UNKNOWN); exactly one caller
 * becomes the cleanup owner and concurrent callers wait for it and observe the
 * same completion; then release remaining UNCOMMITTED tokens once; committed Q_n
 * not reversed; ordered drain R. Returns only when no outcome is unresolved. */
int  dpl_ledger_abort(struct dpl_ledger *l);
int  dpl_ledger_is_fatal(const struct dpl_ledger *l);

/* PUBLICATION CALLBACK CONTRACT (no ledger lock across callback; no fake-publisher lock inside ledger):
 * publish_begin atomically fatal-check + ordered + MATERIALIZED->PUBLISHING + register in-flight.
 * external callback (not holding l->mu) guarantees exactly ONE outcome report:
 *   definitely-not-committed -> dpl_ledger_publish_fail
 *   definitely-committed     -> external Q_n reflected with dpl_ledger_set_queue, then dpl_ledger_publish_committed
 *   unknown                  -> dpl_ledger_publish_unknown, then later exactly one of
 *                               dpl_ledger_publish_committed / dpl_ledger_publish_fail
 * no publish_fail unless no external commit. no callback reports twice.
 * publish_committed/fail/unknown allowed if fatal latched AFTER publish_begin for genuine in-flight;
 * no new publish after fatal. notify_success/notify_failed are separate post-commit notification,
 * not callback in-flight outcome; no required notify after abort.
 * abort: latch fatal + block new + wait in-flight==0 + single-owner reconcile + drain; callback
 * cannot synchronously call abort on own ledger; destroy after quiesce + join ALL other threads;
 * not concurrent API use. single lock order: l->mu only; never acquire external lock under l->mu. */

/* ordered resolution of cancelled; no production major; skips cancelled in order */
int  dpl_ledger_resolve_cancelled(struct dpl_ledger *l, uint64_t id);

int  dpl_ledger_check_invariants(struct dpl_ledger *l);
/* safe snapshot under lock; caller provides U_n/Q_n arrays num_nodes (may be NULL) */
int  dpl_ledger_snapshot(struct dpl_ledger *l, struct dpl_ledger_snapshot *out,
                         uint64_t *U_n_buf, uint64_t *Q_n_buf);
/* safe copy of one live (non-FREE/RESOLVED) claim under lock; DPL_ERR_INVALID otherwise */
int  dpl_ledger_claim_get(struct dpl_ledger *l, uint64_t id, struct dpl_claim *out);

#ifdef __cplusplus
}
#endif
#endif
