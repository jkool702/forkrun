/* WO-NUMA-PIPELINED-MADV-POPULATE-WRITE-STAGE0
 *
 * Standalone experimental prototype. NOT production. Does NOT modify or
 * integrate with stage0/dist_ingest engine. Tests whether a bounded
 * pipeline of speculative destination-slot reservations + node-local
 * MADV_POPULATE_WRITE workers can move memory materialization out of the
 * critical path of NUMA ingest.
 *
 * Bounded ring of future destination slots backed by ONE shared memfd
 * (MAP_SHARED). Slot boundaries + lengths page-aligned; total backing
 * bounded by num_nodes * slots_per_node * slot_size (+ staging +
 * bookkeeping, reported). Reservation != claim on input; global input
 * offset advances only on actual received bytes. Explicit slot state
 * machine + generation checks. Actual stdin (not file pread); staging
 * buffer + explicit memcpy; ordered single reader; consumer validates +
 * acks before reclamation; reclamation via fallocate(PUNCH_HOLE|KEEP_SIZE);
 * no silent fallback; failure propagates; no prepared==success-on-madvise-
 * return alone.
 *
 * Modes: lazy | serial_madvise | pipeline_madvise (same mapping/ring/
 * staging/reader/consumer/reclamation; only preparation strategy differs).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef SYS_set_mempolicy
#ifdef __NR_set_mempolicy
#define SYS_set_mempolicy __NR_set_mempolicy
#endif
#endif
#ifndef SYS_get_mempolicy
#ifdef __NR_get_mempolicy
#define SYS_get_mempolicy __NR_get_mempolicy
#endif
#endif
#ifndef SYS_move_pages
#ifdef __NR_move_pages
#define SYS_move_pages __NR_move_pages
#endif
#endif
#define MPOL_BIND 2
#define MPOL_PREFERRED 1

#define MAX_NODES 1024
#define THP_DEFAULT_SLOT (2UL*1024*1024)

typedef enum { FREE=0, RESERVED, PREPARING, READY, ASSIGNED, COPYING,
               PUBLISHED, CONSUMED, RECLAIMING, QUARANTINED } slot_state_t;
static const char *state_name(slot_state_t s){
    switch(s){case FREE:return"FREE";case RESERVED:return"RESERVED";case PREPARING:return"PREPARING";
    case READY:return"READY";case ASSIGNED:return"ASSIGNED";case COPYING:return"COPYING";
    case QUARANTINED:return"QUARANTINED";
    case PUBLISHED:return"PUBLISHED";case CONSUMED:return"CONSUMED";case RECLAIMING:return"RECLAIMING";}return"?";}

typedef struct { uint64_t ns; } dur_t;
typedef struct { uint64_t t0,t1; int node; } interval_t;

static uint64_t now_ns(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (uint64_t)ts.tv_sec*1000000000ULL+(uint64_t)ts.tv_nsec; }

typedef struct {
    uint64_t id;            /* stable slot id */
    uint64_t generation;    /* bumped each reclaim; stale completions rejected */
    int node;               /* assigned numa node */
    size_t offset;          /* mapping offset */
    size_t capacity;        /* slot_size */
    size_t valid_len;       /* actual bytes received */
    uint64_t input_off;     /* actual global input offset assigned */
    slot_state_t state;
    int prep_ok; int prep_errno;       /* preparation result */
    uint64_t prep_start_ns, prep_end_ns;
    uint64_t assign_ns, arrival_ns, copy_start_ns, copy_end_ns, publish_ns, consume_ns, reclaim_start_ns, reclaim_end_ns;
    int prepared_before_assign;        /* READY recorded before assignment */
    uint64_t checksum;                /* FNV-1a copy-integrity (staged==dest) */
    /* per-slot accounting */
    pthread_mutex_t mu;
    pthread_cond_t cv;
} slot_t;

typedef struct { int node; int cpu; int pinned; int policy_ok; int policy_errno; } affinity_result_t;

typedef struct {
    int node;
    size_t staging_capacity;
    unsigned char *staging;   /* preallocated, prepared, per-node staging */
    int staging_policy_ok; int staging_errno;
} staging_t;

/* ------- per-node stats ------- */
typedef struct {
    _Atomic uint64_t slots; _Atomic uint64_t bytes; _Atomic uint64_t prep_ops; _Atomic uint64_t prep_ns; _Atomic uint64_t prep_fail;
    _Atomic uint64_t copied_bytes; _Atomic uint64_t copy_ns; _Atomic uint64_t minflt; _Atomic uint64_t majflt;
    _Atomic uint64_t placed_on_node; _Atomic uint64_t placed_other; _Atomic uint64_t placed_unknown; _Atomic uint64_t placement_samples; _Atomic uint64_t placement_ns;
} node_stat_t; /* C11 atomics: multi-worker-per-node safe */

/* ------- engine ------- */
/* CORRECTIONS-6 P2: per-worker records are DYNAMICALLY allocated (sized to
   validated num_prep); no fixed 4096 cap; no masking; `started`/`valid`. */
typedef struct {
    int created;              /* pthread_create returned 0 */
    int started;              /* thread actually entered */
    int valid;                /* started && recorded cpu+policy */
    int finished;             /* thread exiting */
    int node;                 /* physical node */
    int observed_cpu; int selected_cpu; /* observed_cpu; selected_cpu deprecated alias */
    int affinity_cpu_count;   /* number of CPUs in effective node-local mask */
    cpu_set_t affinity_mask;  /* effective node-local CPU mask (intersect original) */
    int effective_mempolicy;  /* returned by set_thread_policy_node */
} prep_worker_rec_t;
/* per-node reader observation (reader can migrate; single reader thread) */
typedef struct { int observed; int node; int observed_cpu; int selected_cpu; int affinity_cpu_count; cpu_set_t affinity_mask; int effective_mempolicy; unsigned long slots; } reader_node_obs_t;

typedef struct {
    /* config */
    int mode;                 /* 0 lazy,1 serial,2 pipeline */
    size_t slot_size; int slots_per_node; int workers_per_node; int total_slots;
    int num_nodes; int nodes[MAX_NODES];   /* sparse physical node ids */
    int integrity;                          /* 1=full default; 0=diagnostic */
    long consumer_delay_ns;
    int placement_sampling;
    const char *seam;         /* failure injection */
    const char *json_out;
    /* mapping */
    int memfd; unsigned char *map; size_t map_len; size_t map_align; size_t total_capacity;
    void *map_reserved_base; size_t map_reserved_len;
    slot_t *slots; int num_slots;
    staging_t *staging;
    /* state */
    pthread_t *prep_threads; int num_prep;
    prep_worker_rec_t *prep_recs; _Atomic int num_prep_started;
    pthread_t consumer_tid; pthread_t reader_tid;
    atomic_int stop; atomic_int failed; atomic_int shutting_down; atomic_int reader_done; atomic_int eintr_injected; atomic_int stale_gen_injected;
    int failed_errno; char fail_msg[256];
    int cleanup_errno; char cleanup_msg[256]; /* P2: secondary reclamation/cleanup error preserved separately */
    pthread_mutex_t mu; pthread_cond_t cv_ready; pthread_cond_t cv_free; pthread_cond_t cv_pub; pthread_cond_t cv_done;
    /* actual input accounting (separate from reserved/preparing) */
    atomic_ullong total_received, total_copied, total_published, total_consumed;
    atomic_ullong slots_completed;
    atomic_ullong next_pub_off;      /* next expected publish order */
    atomic_ullong next_consume_off;  /* ordered consumer */
    /* measurement */
    atomic_ullong input_wait_ns, slot_wait_ns, copy_ns, prepare_busy_ns[MAX_NODES];
    atomic_ullong input_wait_open_ns; atomic_int reader_blocked_input;
    atomic_ullong overlap_summed_ns, prep_completed_during_input_wait; atomic_ullong prep_during_block_count;
    atomic_ullong bytes_copied_prepared, bytes_copied_lazy;
    atomic_ullong ready_at_assign, ready_after_arrival; atomic_ullong no_prepared_count;
    /* capture prep intervals + reader wait intervals for union wall */
    /* simplified union: we accumulate overlap summed; union ~= ... computed via sweep at end from logs */
    atomic_ullong prepared_total_bytes;
    /* intervals for overlap (under mu) */
    interval_t *prep_iv; size_t prep_iv_n, prep_iv_cap;
    interval_t *wait_iv; size_t wait_iv_n, wait_iv_cap;
    atomic_ullong reader_minflt, reader_majflt; atomic_ullong checksum_ns;   /* reader-thread total; legacy */
    atomic_ullong direct_ingest_bytes;
    atomic_ullong direct_read_syscall_ns;     /* accumulated elapsed around actual read() syscalls (uma_direct); NOT poll/wait/checksum */
    atomic_ullong direct_receive_elapsed_ns;  /* optional: complete receive op incl poll/input-wait (uma_direct) */
    /* fault scopes: distinct direct-read vs memcpy; not conflated */
    atomic_ullong direct_read_minflt, direct_read_majflt;   /* around direct read() (uma_direct) */
    atomic_ullong memcpy_minflt, memcpy_majflt;             /* around staging->dest memcpy (NUMA modes); 0 uma_direct */
    atomic_ullong staging_memcpy_ops;                       /* actual staging->dest memcpy operations; uma_direct=0 */
    atomic_ullong consumed_stream_fnv1a;                    /* ordered consumer stream FNV-1a 64; independent known-answer oracle */
    atomic_ullong input_checksum_ns, input_checksum_ops;            /* input per-slot checksum */
    atomic_ullong consumer_slot_checksum_ns, consumer_slot_checksum_ops;  /* consumer per-slot checksum+compare */
    atomic_ullong consumer_stream_checksum_ns, consumer_stream_checksum_ops; /* ordered-stream checksum */
    atomic_ullong hole_punch_ops_success, hole_punch_ns_success, hole_punch_fail_count, hole_punch_ns_fail; /* bracket fallocate PUNCH_HOLE */
    atomic_ullong staging_memcpy_ns;                                /* inside staging->dest memcpy */
    atomic_ullong thread_create_ns, thread_join_ns;                 /* pthread_create + join; NOT subtracted */
    _Atomic int reader_selected_cpu;
    _Atomic int reader_selected_node;        /* actual node for last selected cpu */
    _Atomic int reader_effective_policy;     /* reader's own captured policy */
    _Atomic int reader_affinity_cpu_count;    /* size of effective node-local mask */
    cpu_set_t reader_affinity_mask;           /* effective node-local CPU mask */
    reader_node_obs_t *reader_obs;           /* per-node reader observations */
    /* round-robin */
    atomic_int rr;
    /* consumer ordering queue (published list) */
    slot_t **pub_q; int pub_cap, pub_n, pub_head;
    /* per-node */
    node_stat_t node_stat[MAX_NODES];
    /* topology */
    int allowed_cpus_count; 
    /* generation for shutdown */
} engine_t;

/* ---------- failure injection ---------- */
static int seam_has(engine_t *e, const char *name){
    if(!e->seam || !name || !*name) return 0;
    size_t nl=strlen(name); const char *p=e->seam;
    while(*p){
        const char *comma=strchr(p,','); size_t len=comma?(size_t)(comma-p):strlen(p);
        if(len==nl && strncmp(p,name,nl)==0) return 1;
        if(!comma) break; p=comma+1;
    }
    return 0;
}
/* CORRECTIONS-6 P1: ONE consistent locking contract.
   `record_cleanup_error_locked` REQUIRES the caller to already hold e->mu.
   `record_cleanup_error` REQUIRES the caller NOT to hold e->mu. */
static void record_cleanup_error_locked(engine_t *e, int err, const char *msg){
    /* preserve secondary reclamation/cleanup error separately; primary intact; first-cleanup-wins */
    if(e->cleanup_errno==0){ e->cleanup_errno = err; snprintf(e->cleanup_msg, sizeof e->cleanup_msg, "%s", msg); }
}
static void record_cleanup_error(engine_t *e, int err, const char *msg){
    pthread_mutex_lock(&e->mu);
    record_cleanup_error_locked(e, err, msg);
    pthread_mutex_unlock(&e->mu);
}

static _Atomic int g_effective_policy[MAX_NODES]; /* 0=unknown,MPOL_PREFERRED=1,MPOL_BIND=2 */
static _Atomic int g_numa_policy_calls; static _Atomic int g_numa_affinity_ops; static _Atomic int g_numa_mbind_calls; static _Atomic int g_numa_madvise_calls; /* prove absence in uma_direct */
/* CORRECTIONS-7 P2: explicitly atomic_init EVERY atomic member (incl.
   arrays + nested per-node counters); do NOT rely on memset-zero. */
static void engine_init_atomics(engine_t *e){
    atomic_init(&e->num_prep_started,0);
    atomic_init(&e->stop,0); atomic_init(&e->failed,0); atomic_init(&e->shutting_down,0);
    atomic_init(&e->reader_done,0); atomic_init(&e->eintr_injected,0); atomic_init(&e->stale_gen_injected,0);
    atomic_init(&e->total_received,0); atomic_init(&e->total_copied,0); atomic_init(&e->total_published,0); atomic_init(&e->total_consumed,0);
    atomic_init(&e->slots_completed,0); atomic_init(&e->next_pub_off,0); atomic_init(&e->next_consume_off,0);
    atomic_init(&e->input_wait_ns,0); atomic_init(&e->slot_wait_ns,0); atomic_init(&e->copy_ns,0);
    for(int i=0;i<MAX_NODES;i++){ atomic_init(&e->prepare_busy_ns[i],0); atomic_init(&g_effective_policy[i],0); }
    atomic_init(&g_numa_policy_calls,0); atomic_init(&g_numa_affinity_ops,0); atomic_init(&g_numa_mbind_calls,0); atomic_init(&g_numa_madvise_calls,0);
    atomic_init(&e->input_wait_open_ns,0); atomic_init(&e->reader_blocked_input,0);
    atomic_init(&e->overlap_summed_ns,0); atomic_init(&e->prep_completed_during_input_wait,0); atomic_init(&e->prep_during_block_count,0);
    atomic_init(&e->bytes_copied_prepared,0); atomic_init(&e->bytes_copied_lazy,0);
    atomic_init(&e->ready_at_assign,0); atomic_init(&e->ready_after_arrival,0); atomic_init(&e->no_prepared_count,0);
    atomic_init(&e->prepared_total_bytes,0); atomic_init(&e->reader_minflt,0); atomic_init(&e->reader_majflt,0); atomic_init(&e->checksum_ns,0); atomic_init(&e->direct_ingest_bytes,0); atomic_init(&e->direct_read_syscall_ns,0); atomic_init(&e->direct_receive_elapsed_ns,0);
    atomic_init(&e->direct_read_minflt,0); atomic_init(&e->direct_read_majflt,0); atomic_init(&e->memcpy_minflt,0); atomic_init(&e->memcpy_majflt,0); atomic_init(&e->staging_memcpy_ops,0); atomic_init(&e->consumed_stream_fnv1a,14695981039346656037ULL);
    atomic_init(&e->input_checksum_ns,0); atomic_init(&e->input_checksum_ops,0);
    atomic_init(&e->consumer_slot_checksum_ns,0); atomic_init(&e->consumer_slot_checksum_ops,0);
    atomic_init(&e->consumer_stream_checksum_ns,0); atomic_init(&e->consumer_stream_checksum_ops,0);
    atomic_init(&e->hole_punch_ops_success,0); atomic_init(&e->hole_punch_ns_success,0);
    atomic_init(&e->hole_punch_fail_count,0); atomic_init(&e->hole_punch_ns_fail,0);
    atomic_init(&e->staging_memcpy_ns,0); atomic_init(&e->thread_create_ns,0); atomic_init(&e->thread_join_ns,0);
    atomic_init(&e->reader_selected_cpu,0); atomic_init(&e->reader_selected_node,0); atomic_init(&e->reader_effective_policy,0);
    atomic_init(&e->rr,0);
    for(int i=0;i<MAX_NODES;i++){ node_stat_t *ns=&e->node_stat[i];
        atomic_init(&ns->slots,0); atomic_init(&ns->bytes,0); atomic_init(&ns->prep_ops,0); atomic_init(&ns->prep_ns,0); atomic_init(&ns->prep_fail,0);
        atomic_init(&ns->copied_bytes,0); atomic_init(&ns->copy_ns,0); atomic_init(&ns->minflt,0); atomic_init(&ns->majflt,0);
        atomic_init(&ns->placed_on_node,0); atomic_init(&ns->placed_other,0); atomic_init(&ns->placed_unknown,0); atomic_init(&ns->placement_samples,0); atomic_init(&ns->placement_ns,0); }
}

/* CORRECTIONS-7 P2: ONE consistent stop-and-wake mechanism.
   Sets `stop` and broadcasts EVERY condition variable so no sleeper is
   stranded; no wait-after-stop. Caller may hold e->mu or not (broadcast
   while not holding is permitted; callers we control hold it). */
static void engine_stop_wake(engine_t *e){
    atomic_store(&e->stop,1);
    pthread_cond_broadcast(&e->cv_ready); pthread_cond_broadcast(&e->cv_free);
    pthread_cond_broadcast(&e->cv_pub); pthread_cond_broadcast(&e->cv_done);
}

static void engine_fail(engine_t *e, int err, const char *msg){
    /* P1: first-failure recording is single-writer (mutex-protected); concurrent
       workers can't corrupt failed_errno/fail_msg; atomic `failed` + `stop`. */
    pthread_mutex_lock(&e->mu);
    if(!atomic_load(&e->failed)){
        atomic_store(&e->failed,1);
        e->failed_errno = err;                       /* first failure wins */
        snprintf(e->fail_msg, sizeof e->fail_msg, "%s", msg);
    }
    engine_stop_wake(e);
    pthread_mutex_unlock(&e->mu);
}

/* ---------- NUMA ---------- */
static int parse_node_list(const char *s, int *out, int max){
    int n=0; const char *p=s;
    while(p && *p && n<max){
        while(*p==' '||*p==','||*p=='\t') p++;
        if(!*p) break;
        char *end=NULL; long v=strtol(p,&end,10);
        if(end==p) return -1;
        if(v<0||v>=MAX_NODES) return -1;
        out[n++]=(int)v; p=end;
    }
    return n;
}
static int read_str(const char *path, char *buf, size_t n){
    int fd=open(path,O_RDONLY); if(fd<0) return -1;
    ssize_t r=read(fd,buf,n-1); close(fd); if(r<0) return -1; buf[r]=0; return 0;
}
static int discover_online_nodes(int *out,int max){
    char buf[8192];
    if(read_str("/sys/devices/system/node/online",buf,sizeof buf)!=0) return -1;
    /* parse lists like "0-3,8" */
    int n=0; char *p=buf;
    while(*p && n<max){
        while(*p==' '||*p=='\n'||*p==','||*p=='\t') p++;
        if(!*p) break;
        char *end; long a=strtol(p,&end,10); if(end==p) break;
        long b=a; p=end;
        if(*p=='-'){ p++; b=strtol(p,&end,10); if(end==p){b=a;} p=end; }
        if(a<0)a=0; if(b>=MAX_NODES)b=MAX_NODES-1;
        for(long v=a;v<=b && n<max;v++) out[n++]=(int)v;
    }
    return n;
}
/* CORRECTIONS-7 P2: normalize node list: sort + dedupe (no duplicate physical nodes). */
static int cmp_int(const void *a,const void *b){ int x=*(const int*)a,y=*(const int*)b; return (x>y)-(x<y); }
static int normalize_nodes(int *nodes,int n){
    if(n<=0) return n;
    qsort(nodes,(size_t)n,sizeof(int),cmp_int);
    int m=1; for(int i=1;i<n;i++){ if(nodes[i]!=nodes[m-1]) nodes[m++]=nodes[i]; }
    return m;
}
/* pin current thread to first allowed CPU on `node` */
static int node_pos(engine_t *e,int node){ for(int i=0;i<e->num_nodes;i++) if(e->nodes[i]==node) return i; return -1; }

static cpu_set_t g_original_cpuset; static int g_original_cpuset_known=0; /* full allowed mask BEFORE any pinning */


/* WO-NUMA-PREFAULT-NODE-LOCAL-CPU-AFFINITY-1: NODE-LOCAL CPU MASK, not singleton.
   Parse node cpulist; intersect original process mask; apply ALL; readback verify;
   fail closed; no fallback to first/other CPU. observed_cpu != permanent binding. */

/* parse "0-3,8,10-12" -> int list; returns count. */
static int parse_cpulist(const char *buf, int *out, int max){
    int n=0; const char *p=buf;
    if(!p) return 0;
    while(*p && n<max){
        while(*p==' '||*p=='\n'||*p==','||*p=='\t') p++;
        if(!*p) break;
        char *end; long a=strtol(p,&end,10); if(end==p) break; long b=a; p=end;
        if(*p=='-'){ p++; b=strtol(p,&end,10); if(end==p){b=a;} p=end; }
        if(a<0) a=0; if(b<a) b=a;
        for(long v=a;v<=b && n<max;v++) out[n++]=(int)v;
    }
    return n;
}

/* effective node-local mask = node cpulist INTERSECT original process mask. */
static int build_node_cpu_mask(int node, cpu_set_t *mask_out){
    if(!mask_out) return EINVAL;
    CPU_ZERO(mask_out);
    if(!g_original_cpuset_known) return EPERM;   /* fail-closed: original mask must be captured */
    char path[256], buf[8192];
    snprintf(path,sizeof path,"/sys/devices/system/node/node%d/cpulist",node);
    int list[4096]; int nl=0;
    if(read_str(path,buf,sizeof buf)==0) nl=parse_cpulist(buf,list,4096);
    /* intersect with ORIGINAL allowed mask captured before ANY pinning; no CPU outside */
    for(int i=0;i<nl;i++){
        int c=list[i];
        if(c>=0 && c<CPU_SETSIZE && CPU_ISSET(c,&g_original_cpuset)) CPU_SET(c,mask_out);
    }
    if(CPU_COUNT(mask_out)<1) return EPERM;      /* empty intersection -> fail closed */
    return 0;
}

static int pin_to_node(int node, int *observed_cpu, cpu_set_t *mask_out){
    atomic_fetch_add(&g_numa_affinity_ops,1);   /* uma_direct does NOT call this */
    cpu_set_t set;
    int brc=build_node_cpu_mask(node,&set);
    if(brc!=0) return brc;
    if(sched_setaffinity(0,sizeof set,&set)!=0) return errno;
    /* read back EFFECTIVE affinity; verify nonempty + no CPU outside intersection */
    cpu_set_t got; CPU_ZERO(&got);
    if(sched_getaffinity(0,sizeof got,&got)!=0) return errno;
    if(CPU_COUNT(&got)<1) return EPERM;
    if(!CPU_EQUAL(&got,&set)){ /* effective mask differs from requested intersection */
        /* verify no CPU outside requested intersection; require requested subset retained */
        cpu_set_t extra; CPU_ZERO(&extra);
        CPU_AND(&extra,&got,&set); if(!CPU_EQUAL(&extra,&set)) return EPERM; /* requested CPU dropped */
        /* extra CPUs outside intersection are not permitted by spec */
        if(CPU_COUNT(&got)!=CPU_COUNT(&set)) return EPERM;
    }
    if(mask_out) *mask_out=got;
    /* OBSERVED cpu at sampling time (not a permanent singleton binding) */
    if(observed_cpu){ int c=sched_getcpu(); *observed_cpu=(c>=0)?c:-1; }
    return 0;
}

/* per-thread memory policy: set_mempolicy syscall (not just mbind on range).
   CORRECTIONS-6 P2: return effective policy to CALLER via `effective_out`
   (NULL allowed); do NOT require callers to reread a shared global. */
static int set_thread_policy_node(int node, int *effective_out){
    atomic_fetch_add(&g_numa_policy_calls,1); if(effective_out) *effective_out=0;
#ifdef SYS_set_mempolicy
    unsigned long maxnode=(unsigned long)node+2; size_t mbytes=(maxnode+7UL)/8UL; size_t mul=(mbytes+sizeof(unsigned long)-1)/sizeof(unsigned long);
    unsigned long *mask=calloc(mul?mul:1,sizeof(unsigned long)); if(!mask) return ENOMEM;
    mask[node/(int)(sizeof(unsigned long)*8)] |= 1UL << (node % (int)(sizeof(unsigned long)*8));
    long rc=syscall(SYS_set_mempolicy, MPOL_BIND, mask, maxnode); int err=errno; free(mask);
    if(rc!=0){
        /* fall back to MPOL_PREFERRED */
        unsigned long *mask2=calloc(mul?mul:1,sizeof(unsigned long)); if(!mask2) return err?err:EINVAL;
        mask2[node/(int)(sizeof(unsigned long)*8)] |= 1UL << (node % (int)(sizeof(unsigned long)*8));
        rc=syscall(SYS_set_mempolicy, MPOL_PREFERRED, mask2, maxnode); err=errno; free(mask2);
        if(rc!=0) return err?err:EINVAL;
        atomic_store(&g_effective_policy[node], MPOL_PREFERRED); /* per-node diagnostic */
        if(effective_out) *effective_out=MPOL_PREFERRED;         /* per-caller authoritative */
        return 0;
    }
    atomic_store(&g_effective_policy[node], MPOL_BIND);
    if(effective_out) *effective_out=MPOL_BIND;
    return 0;
#else
    (void)node; return ENOTSUP;
#endif
}
/* mbind on a range too (defense in depth; NOT a substitute for per-thread policy) */
static int mbind_range(void *addr,size_t len,int node){
    atomic_fetch_add(&g_numa_mbind_calls,1);
#ifdef SYS_mbind
    unsigned long maxnode=(unsigned long)node+2; size_t mbytes=(maxnode+7UL)/8UL; size_t mul=(mbytes+sizeof(unsigned long)-1)/sizeof(unsigned long);
    unsigned long *mask=calloc(mul?mul:1,sizeof(unsigned long)); if(!mask) return ENOMEM;
    mask[node/(int)(sizeof(unsigned long)*8)] |= 1UL << (node % (int)(sizeof(unsigned long)*8));
    long rc=syscall(SYS_mbind, addr, len, MPOL_PREFERRED, mask, maxnode, 0); int err=errno; free(mask);
    return rc!=0?(err?err:EINVAL):0;
#else
    (void)addr;(void)len;(void)node; return ENOTSUP;
#endif
}

/* ---------- slot transitions (checked) ---------- */
static int slot_transition(slot_t *s, slot_state_t from, slot_state_t to){
    /* caller holds s->mu or engine lock */
    if(s->state!=from) return -1;
    s->state=to; return 0;
}
#define SLOT_TRANSITION_CHECKED(s, from, to) do { if(slot_transition((s),(from),(to))!=0){ fprintf(stderr,"invalid slot transition %s->%s on slot %llu gen %llu\n", state_name(from), state_name(to), (unsigned long long)(s)->id,(unsigned long long)(s)->generation); _exit(70);} } while(0)

/* ---------- preparation worker ---------- */
static void *prep_worker(void *arg){
    engine_t *e=arg; 
    /* node assigned via thread-specific... pass node in a small struct */
    return NULL;
}
typedef struct { engine_t *e; int node; int worker_idx; int selected_cpu; } prep_arg_t;

static void *prep_thread(void *arg){
    prep_arg_t *pa=arg; engine_t *e=pa->e; int node=pa->node;
    int chosen=-1;
    /* CORRECTIONS-6 P2: dynamic per-worker record (no fixed 4096; no masking) */
    prep_worker_rec_t *wrec = (pa->worker_idx>=0 && pa->worker_idx < e->num_prep && e->prep_recs) ? &e->prep_recs[pa->worker_idx] : NULL;
    if(wrec){ wrec->node=node; wrec->selected_cpu=-1; wrec->observed_cpu=-1; wrec->affinity_cpu_count=0; CPU_ZERO(&wrec->affinity_mask); wrec->effective_mempolicy=0; wrec->started=1; wrec->valid=0; }
    atomic_fetch_add(&e->num_prep_started,1);
    if(seam_has(e,"affinity")){ engine_fail(e,EPERM,"injected affinity failure"); if(wrec)wrec->finished=1; free(pa); return NULL; }
    cpu_set_t wmask; CPU_ZERO(&wmask);
    int prc=pin_to_node(node,&chosen,&wmask);
    if(prc==0){ pa->selected_cpu=chosen; if(wrec){ wrec->observed_cpu=chosen; wrec->selected_cpu=chosen; wrec->affinity_cpu_count=CPU_COUNT(&wmask); wrec->affinity_mask=wmask; } }
    if(prc!=0){ engine_fail(e,prc,"preparation worker CPU affinity failure"); if(wrec)wrec->finished=1; free(pa); return NULL; }
    if(seam_has(e,"mempolicy")){ engine_fail(e,EPERM,"injected mempolicy failure"); if(wrec)wrec->finished=1; free(pa); return NULL; }
    int eff=0; int mrc=set_thread_policy_node(node,&eff);
    if(mrc!=0){ engine_fail(e,mrc,"preparation worker memory-policy setup failure"); if(wrec)wrec->finished=1; free(pa); return NULL; }
    /* per-worker policy from RETURNED value; not last-writer shared global */
    if(wrec){ wrec->effective_mempolicy=eff; wrec->valid=1; }
    (void)mbind_range(NULL,0,node); /* per-thread policy is authoritative */

    while(!atomic_load(&e->stop)){
        /* acquire a FREE slot on this node: FREE->RESERVED->PREPARING */
        slot_t *s=NULL; uint64_t mygen=0; void *addr=NULL; size_t len=0;
        pthread_mutex_lock(&e->mu);
        while(!atomic_load(&e->stop)){
            for(int i=0;i<e->num_slots;i++){
                slot_t *cand=&e->slots[i];
                if(cand->node!=node) continue;
                if(cand->state==FREE){
                    SLOT_TRANSITION_CHECKED(cand,FREE,RESERVED);
                    SLOT_TRANSITION_CHECKED(cand,RESERVED,PREPARING);
                    mygen=cand->generation; s=cand;
                    addr=(unsigned char*)e->map + cand->offset; len=cand->capacity;
                    break;
                }
            }
            if(s) break;
            if(atomic_load(&e->failed)){pthread_mutex_unlock(&e->mu);if(wrec)wrec->finished=1;free(pa);return NULL;}
            /* wait for a slot to be reclaimed */
            if(seam_has(e,"shutdown-prep")){ engine_stop_wake(e); break; } /* CORRECTIONS-7: wake ALL; no wait-after-stop */
            pthread_cond_wait(&e->cv_free,&e->mu);
        }
        pthread_mutex_unlock(&e->mu);
        if(!s) break;

        uint64_t t0=now_ns();
        int ok=1, perrno=0; int injected=0;
        if(seam_has(e,"madvise")){ ok=0; perrno=EIO; injected=1; }
        else if(seam_has(e,"partial-prep")){ ok=0; perrno=EINTR; injected=1; }
        else {
            /* executing thread does MADV_POPULATE_WRITE under intended policy */
            atomic_fetch_add(&g_numa_madvise_calls,1); if(madvise(addr,len,MADV_POPULATE_WRITE)!=0){ ok=0; perrno=errno; }
        }
        uint64_t t1=now_ns();

        /* optional placement sampling (distinguishable; not in timed copy) */
        uint64_t ps0=now_ns();
        if(e->placement_sampling && ok && !injected){
#ifdef SYS_move_pages
            long pg=sysconf(_SC_PAGESIZE); if(pg<=0)pg=4096;
            size_t numpages=len/(size_t)pg; size_t lim=numpages<256?numpages:256; if(lim<1)lim=1;
            void **addrs=calloc(lim,sizeof(void*)); int *status=calloc(lim,sizeof(int));
            if(addrs&&status){
                size_t step=numpages>lim?numpages/lim:1;
                for(size_t k=0;k<lim;k++){ size_t idx=k*step; if(idx>=numpages)idx=numpages-1; addrs[k]=(unsigned char*)addr+idx*(size_t)pg; }
                long rc=syscall(SYS_move_pages,0,(unsigned long)lim,addrs,NULL,status,0);
                node_stat_t *ns=&e->node_stat[node]; atomic_fetch_add(&ns->placement_samples,lim); atomic_fetch_add(&ns->placement_ns,now_ns()-ps0);
                if(rc==0){ for(size_t k=0;k<lim;k++){ if(status[k]==node)atomic_fetch_add(&ns->placed_on_node,1); else if(status[k]>=0)atomic_fetch_add(&ns->placed_other,1); else atomic_fetch_add(&ns->placed_unknown,1); } }
                else atomic_fetch_add(&ns->placed_unknown,lim);
            }
            free(addrs); free(status);
#endif
        }

        /* commit READY only if still same generation & state */
        pthread_mutex_lock(&e->mu);
        int still_pre = (s->generation==mygen) && (s->state==PREPARING);
        int injected_stale=0;
        if(still_pre && seam_has(e,"stale-gen") && !atomic_exchange(&e->stale_gen_injected,1)){ s->generation++; injected_stale=1; } /* P2: one-shot atomic; real gen mismatch */
        int still = (s->generation==mygen) && (s->state==PREPARING);   /* rejected if gen advanced */
        if(!ok){
            /* failed/partial prep NEVER becomes READY */
            /* P1: failed MADV_POPULATE_WRITE can leave SOME pages populated;
               QUARANTINE + reclaim (punch hole) before reuse; NOT silently FREE. */
            if(still){
                SLOT_TRANSITION_CHECKED(s,PREPARING,RECLAIMING);
                pthread_mutex_unlock(&e->mu);
                int prc=0;
                if(seam_has(e,"punch-hole")) prc=EIO;
                else if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)s->offset,(off_t)s->capacity)!=0) prc=errno;
                pthread_mutex_lock(&e->mu);
                if(prc==0){
                    /* ONLY return to FREE + broadcast if reclamation succeeded */
                    SLOT_TRANSITION_CHECKED(s,RECLAIMING,FREE); s->generation++; s->prep_ok=0; s->prepared_before_assign=0; pthread_cond_broadcast(&e->cv_free);
                } else {
                    /* P1: reclamation failed => QUARANTINED; NOT acquirable; no FREE broadcast */
                    SLOT_TRANSITION_CHECKED(s,RECLAIMING,QUARANTINED);
                }
                pthread_mutex_unlock(&e->mu);
                if(prc!=0){ record_cleanup_error(e,prc,"reclamation after preparation failure"); } /* secondary; primary MADV recorded first */
            } else pthread_mutex_unlock(&e->mu);
            atomic_fetch_add(&e->node_stat[node].prep_fail,1);
            /* record ORIGINAL preparation failure FIRST; reclamation error recorded separately above */
            engine_fail(e, perrno?perrno:EIO, "MADV_POPULATE_WRITE/preparation failure");
            break;
        }
        if(seam_has(e,"shutdown-prep-stop") && still){ engine_stop_wake(e); } /* CORRECTIONS-7: shared stop-and-wake */
        if(still && !atomic_load(&e->stop)){
            s->prep_ok=1; s->prep_errno=0; s->prep_start_ns=t0; s->prep_end_ns=t1;
            SLOT_TRANSITION_CHECKED(s,PREPARING,READY);
            atomic_fetch_add(&e->node_stat[node].prep_ops,1); atomic_fetch_add(&e->node_stat[node].prep_ns,(t1-t0)); atomic_fetch_add(&e->node_stat[node].slots,1);
            atomic_fetch_add(&e->prepare_busy_ns[node], t1-t0);
            /* record prep interval for overlap measurement */
            if(e->prep_iv_n==e->prep_iv_cap){ size_t nc=e->prep_iv_cap?e->prep_iv_cap*2:64; interval_t *nv=realloc(e->prep_iv,nc*sizeof(interval_t)); if(nv){e->prep_iv=nv;e->prep_iv_cap=nc;} }
            if(e->prep_iv_n<e->prep_iv_cap){ e->prep_iv[e->prep_iv_n].t0=t0; e->prep_iv[e->prep_iv_n].t1=t1; e->prep_iv[e->prep_iv_n].node=node; e->prep_iv_n++; }
            /* overlap: reader currently blocked waiting for input? */
            if(atomic_load(&e->reader_blocked_input)){ atomic_fetch_add(&e->prep_completed_during_input_wait,1); atomic_fetch_add(&e->prep_during_block_count,1); }
            atomic_fetch_add(&e->prepared_total_bytes, s->capacity);
            pthread_cond_broadcast(&e->cv_ready);
        } else if(still){
            /* stopping after successful prep before READY: don't silently FREE
               a populated slot; reclaim then FREE, else QUARANTINED. */
            SLOT_TRANSITION_CHECKED(s,PREPARING,RECLAIMING);
            int sprc=0; if(seam_has(e,"punch-hole")||seam_has(e,"shutdown-prep-punch")) sprc=EIO; else if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)s->offset,(off_t)s->capacity)!=0) sprc=errno;
            if(sprc==0){ SLOT_TRANSITION_CHECKED(s,RECLAIMING,FREE); s->generation++; }
            else { /* CORRECTIONS-6 P1: caller holds e->mu -> locked variant; no self-deadlock */
                   record_cleanup_error_locked(e,sprc,"reclamation after shutdown prep"); SLOT_TRANSITION_CHECKED(s,RECLAIMING,QUARANTINED); }
            /* always wake; consumer/reader recheck stop; no stranded sleeper */
            engine_stop_wake(e);
        } else if(injected_stale){
            /* injected stale completion rejected; reclaim populated slot; bounded; no indefinite wait; no stale effect. */
            SLOT_TRANSITION_CHECKED(s,PREPARING,RECLAIMING);
            int sprc=0; if(seam_has(e,"punch-hole")) sprc=EIO; else if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)s->offset,(off_t)s->capacity)!=0) sprc=errno;
            pthread_mutex_unlock(&e->mu);
            engine_fail(e, EIO, "injected stale-generation completion rejected");
            pthread_mutex_lock(&e->mu);
            if(sprc!=0){ /* CORRECTIONS-6 P1: caller holds e->mu -> locked variant; no self-deadlock */
                         record_cleanup_error_locked(e,sprc,"reclamation after injected stale completion"); }
            if(sprc==0){ SLOT_TRANSITION_CHECKED(s,RECLAIMING,FREE); s->generation++; pthread_cond_broadcast(&e->cv_free); } else SLOT_TRANSITION_CHECKED(s,RECLAIMING,QUARANTINED);
        } else { /* stale completion; rejected */ }
        pthread_mutex_unlock(&e->mu);
    }
    if(wrec)wrec->finished=1; free(pa); return NULL;
}

/* ---------- consumer ---------- */
static void *consumer_thread(void *arg){
    engine_t *e=arg;
    while(1){
        slot_t *s=NULL;
        pthread_mutex_lock(&e->mu);
        for(;;){
            if(e->pub_n>0){ s=e->pub_q[e->pub_head]; e->pub_head=(e->pub_head+1)%e->pub_cap; e->pub_n--; break; }
            if(atomic_load(&e->reader_done) && e->pub_n==0){ pthread_mutex_unlock(&e->mu); return NULL; }
            pthread_cond_wait(&e->cv_pub,&e->mu);
        }
        pthread_mutex_unlock(&e->mu);
        s->consume_ns=now_ns();
        /* independent per-slot checksum verified on consumer destination (full mode only) */
        const unsigned char *dp=(const unsigned char*)e->map + s->offset;
        int bytes_ok=1;
        if(e->integrity){
            uint64_t sc0=now_ns();
            uint64_t dcksum=14695981039346656037ULL; for(size_t k=0;k<s->valid_len;k++){ dcksum^=dp[k]; dcksum*=1099511628211ULL; }
            bytes_ok = (dcksum==s->checksum);
            atomic_fetch_add(&e->consumer_slot_checksum_ns, now_ns()-sc0); atomic_fetch_add(&e->consumer_slot_checksum_ops,1);
        } /* diagnostic: no consumer per-slot checksum; ordering still enforced */
        pthread_mutex_lock(&e->mu); uint64_t expect=atomic_load(&e->next_consume_off); pthread_mutex_unlock(&e->mu);
        int seam_consumer=seam_has(e,"consumer");
        int order_ok = (s->input_off==expect);
        if(seam_consumer || !order_ok || !bytes_ok){
            engine_fail(e,EIO, seam_consumer?"injected consumer failure":(!order_ok?"consumer ordering/overlap violation":(!bytes_ok?"consumer byte-content/checksum mismatch":"consumer violation")));
        }
        /* independent ordered-stream known-answer oracle: FNV-1a over consumed bytes in order (full mode only) */
        if(e->integrity){ uint64_t sc1=now_ns(); uint64_t sf=atomic_load(&e->consumed_stream_fnv1a); for(size_t k=0;k<s->valid_len;k++){ sf^=dp[k]; sf*=1099511628211ULL; } atomic_store(&e->consumed_stream_fnv1a,sf);
            atomic_fetch_add(&e->consumer_stream_checksum_ns, now_ns()-sc1); atomic_fetch_add(&e->consumer_stream_checksum_ops,1); }
        atomic_fetch_add(&e->next_consume_off, s->valid_len);
        if(e->consumer_delay_ns>0){ struct timespec ts; ts.tv_sec=e->consumer_delay_ns/1000000000L; ts.tv_nsec=e->consumer_delay_ns%1000000000L; nanosleep(&ts,NULL); }
        atomic_fetch_add(&e->total_consumed, s->valid_len);
        atomic_fetch_add(&e->slots_completed,1);
        if(s->node>=0){ atomic_fetch_add(&e->node_stat[s->node].bytes, s->valid_len); } /* uma_direct: no per-node */
        pthread_mutex_lock(&e->mu); SLOT_TRANSITION_CHECKED(s,PUBLISHED,CONSUMED); s->reclaim_start_ns=now_ns(); SLOT_TRANSITION_CHECKED(s,CONSUMED,RECLAIMING); pthread_mutex_unlock(&e->mu);
        size_t off=s->offset, len=s->capacity; int prc=0;
        uint64_t hp0=now_ns();
        if(seam_has(e,"punch-hole")){ prc=EIO; }   /* injected failure; no syscall; not counted as success */
        else { if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)off,(off_t)len)!=0) prc=errno; }
        uint64_t hp1=now_ns(); uint64_t hp_ns=hp1-hp0;   /* bracket actual hole-punch syscall */
        if(prc==0){ atomic_fetch_add(&e->hole_punch_ops_success,1); atomic_fetch_add(&e->hole_punch_ns_success,hp_ns); }
        else { atomic_fetch_add(&e->hole_punch_fail_count,1); atomic_fetch_add(&e->hole_punch_ns_fail,hp_ns); }
        if(prc!=0){ pthread_mutex_lock(&e->mu); s->reclaim_end_ns=now_ns(); SLOT_TRANSITION_CHECKED(s,RECLAIMING,QUARANTINED); pthread_mutex_unlock(&e->mu); engine_fail(e,prc,"reclamation/hole-punch failure (no silent fallback)"); return NULL; }
        pthread_mutex_lock(&e->mu); s->reclaim_end_ns=now_ns(); s->valid_len=0; s->input_off=0; s->prep_ok=0; s->prepared_before_assign=0; SLOT_TRANSITION_CHECKED(s,RECLAIMING,FREE); s->generation++;
        pthread_cond_broadcast(&e->cv_free); pthread_cond_broadcast(&e->cv_done); pthread_mutex_unlock(&e->mu);
    }
    return NULL;
}

/* ---------- ordered stdin reader ---------- *//* ---------- ordered stdin reader ---------- */
static int reader_read_full(engine_t *e, unsigned char *buf, size_t want, size_t *got_out, int *eof_out){
    size_t done=0; *eof_out=0;
    while(done<want){
        /* measure actual input wait on stdin */
        struct pollfd pfd; pfd.fd=STDIN_FILENO; pfd.events=POLLIN; pfd.revents=0;
        uint64_t w0=now_ns();
        atomic_store(&e->reader_blocked_input,1);
        uint64_t open=atomic_load(&e->input_wait_open_ns); if(!open) atomic_store(&e->input_wait_open_ns,w0);
        int pr;
        do { if(atomic_load(&e->stop)){atomic_store(&e->reader_blocked_input,0); return 0;}
             pr=poll(&pfd,1,100); } while(pr<0 && errno==EINTR);
        uint64_t w1=now_ns();
        atomic_store(&e->reader_blocked_input,0);
        atomic_fetch_add(&e->input_wait_ns, w1-w0);
        /* record input-wait interval for overlap measurement (under mu) */
        pthread_mutex_lock(&e->mu);
        if(e->wait_iv_n==e->wait_iv_cap){ size_t nc=e->wait_iv_cap?e->wait_iv_cap*2:256; interval_t *nv=realloc(e->wait_iv,nc*sizeof(interval_t)); if(nv){e->wait_iv=nv;e->wait_iv_cap=nc;} }
        if(e->wait_iv_n<e->wait_iv_cap && w1>w0){ e->wait_iv[e->wait_iv_n].t0=w0; e->wait_iv[e->wait_iv_n].t1=w1; e->wait_iv[e->wait_iv_n].node=-1; e->wait_iv_n++; }
        pthread_mutex_unlock(&e->mu);
        if(seam_has(e,"shutdown-reader-input")){ engine_stop_wake(e); break; } /* CORRECTIONS-7 */
        if(pr<0){ *got_out=done; return errno; }
        if(pr==0) continue; /* timeout; re-check stop */
        if(!(pfd.revents & (POLLIN|POLLHUP))){ if(pfd.revents&POLLERR){*got_out=done;return EIO;} continue; }
        ssize_t r;
        if(seam_has(e,"read")){ r=-1; errno=EIO; }
        else if(seam_has(e,"read-after-partial") && done>0 && atomic_load(&e->total_received) >= e->slot_size){ r=-1; errno=EIO; } /* fatal AFTER current read got bytes AND a preceding complete slot */
        else if(seam_has(e,"eintr") && done==0 && want>0 && !atomic_exchange(&e->eintr_injected,1)){ r=-1; errno=EINTR; } /* one-shot atomic; seam config immutable */
        else { /* CORRECTIONS-3: __uma first; pre-read snapshot; start-ts immediately before read();
                  read(); end-ts immediately after read() before post snapshot; no timer on non-UMA */
               int __uma=(e->mode==3); struct rusage __ru0,__ru1; uint64_t __r0=0, __r1=0;
               if(__uma){ getrusage(RUSAGE_THREAD,&__ru0); __r0=now_ns(); } /* snapshot THEN start ts; no timer non-UMA */
               r=read(STDIN_FILENO, buf+done, want-done);                   /* actual read path unchanged */
               if(__uma){ __r1=now_ns(); getrusage(RUSAGE_THREAD,&__ru1);   /* end ts immediately after read; before post snapshot */
                   atomic_fetch_add(&e->direct_read_syscall_ns, __r1-__r0); /* around read() ONLY; not poll/wait; excludes pre-read snapshot */
                   /* per-SYSCALL fault deltas; not whole receive op */
                   atomic_fetch_add(&e->direct_read_minflt, (unsigned long)(__ru1.ru_minflt-__ru0.ru_minflt));
                   atomic_fetch_add(&e->direct_read_majflt, (unsigned long)(__ru1.ru_majflt-__ru0.ru_majflt));
                   atomic_fetch_add(&e->reader_minflt, (unsigned long)(__ru1.ru_minflt-__ru0.ru_minflt));
                   atomic_fetch_add(&e->reader_majflt, (unsigned long)(__ru1.ru_majflt-__ru0.ru_majflt)); } }
        if(r<0){ if(errno==EINTR) continue; *got_out=done; return errno; }
        if(r==0){ *eof_out=1; break; }   /* EOF; premature handled by caller */
        done+=(size_t)r;
    }
    *got_out=done; return 0;
}

static void *reader_thread(void *arg){
    engine_t *e=arg;
    size_t slot_size=e->slot_size;
    int eof=0; int rr=0;
    while(!eof && !atomic_load(&e->stop) && !atomic_load(&e->failed)){
        /* acquire a destination slot; hold at most ONE while waiting for input */
        slot_t *s=NULL; uint64_t mygen=0;
        uint64_t sw0=now_ns();
        pthread_mutex_lock(&e->mu);
        int need_ready = (e->mode==2); /* pipeline requires READY */
        while(!atomic_load(&e->stop) && !atomic_load(&e->failed)){
            /* round-robin across nodes, skip nodes with no ready slot */
            for(int k=0;k<e->num_slots;k++){
                int i=(rr+k)%e->num_slots; slot_t *cand=&e->slots[i];
                if(need_ready){
                    if(cand->state==READY){ rr=(i+1)%e->num_slots; s=cand; break; }
                } else {
                    if(cand->state==FREE){ rr=(i+1)%e->num_slots; s=cand; break; }
                }
            }
            if(s) break;
            if(seam_has(e,"shutdown-reader-slot")){ engine_stop_wake(e); break; } /* CORRECTIONS-7 */
            if(need_ready){ if(atomic_load(&e->no_prepared_count)==0){} atomic_fetch_add(&e->no_prepared_count,1); }
            pthread_cond_wait(need_ready?&e->cv_ready:&e->cv_free,&e->mu);
        }
        if(!s){ pthread_mutex_unlock(&e->mu); break; }

        /* acquire */
        int was_ready = (s->state==READY);
        if(need_ready){SLOT_TRANSITION_CHECKED(s,READY,ASSIGNED); }
        else {SLOT_TRANSITION_CHECKED(s,FREE,RESERVED);SLOT_TRANSITION_CHECKED(s,RESERVED,ASSIGNED); }
        mygen=s->generation;
        int snode=s->node;
        size_t soff=s->offset;
        pthread_mutex_unlock(&e->mu);
        uint64_t sw1=now_ns(); atomic_fetch_add(&e->slot_wait_ns, sw1-sw0);

        /* P1-4: node-local copy + per-slot placement parity (NUMA modes only).
           WO-NUMA-PREFAULT-UMA-DIRECT-BASELINE: uma_direct does NOT pin / set policy / mbind. */
        int uma = (e->mode==3);
        if(!uma){
        { int schosen=-1; cpu_set_t rmask; CPU_ZERO(&rmask); int arc=pin_to_node(snode,&schosen,&rmask); if(arc!=0){ engine_fail(e,arc,"reader per-slot CPU affinity failure"); break; }
          atomic_store(&e->reader_selected_cpu,schosen); atomic_store(&e->reader_selected_node,snode); /* observed cpu */
          atomic_store(&e->reader_affinity_cpu_count,CPU_COUNT(&rmask)); e->reader_affinity_mask=rmask; }
        { int reff=0; int mrc=set_thread_policy_node(snode,&reff); if(mrc!=0){ engine_fail(e,mrc,"reader per-slot memory-policy setup failure"); break; }
          atomic_store(&e->reader_effective_policy,reff);
          int rpos=node_pos(e,snode);
          if(rpos>=0 && e->reader_obs){ reader_node_obs_t *ro=&e->reader_obs[rpos];
              ro->observed=1; ro->node=snode; ro->observed_cpu=atomic_load(&e->reader_selected_cpu); ro->selected_cpu=atomic_load(&e->reader_selected_cpu); ro->affinity_cpu_count=atomic_load(&e->reader_affinity_cpu_count); ro->affinity_mask=e->reader_affinity_mask; ro->effective_mempolicy=reff; ro->slots++; } }
        }
        if(e->mode==1){
            /* synchronous MADV control: policy + MADV_POPULATE_WRITE on calling
               thread; measured separately; included in e2e. */
            uint64_t p0=now_ns(); int rc; int injected=0;
            if(seam_has(e,"madvise")){ rc=-1; errno=EIO; injected=1; }
            else { atomic_fetch_add(&g_numa_madvise_calls,1); rc=madvise((unsigned char*)e->map+soff, slot_size, MADV_POPULATE_WRITE); }
            uint64_t p1=now_ns();
            if(rc!=0){
                /* failed MADV_POPULATE_WRITE can leave some pages populated;
                   quarantine + reclaim before reuse; NOT silently FREE. */
                engine_fail(e,errno?errno:EIO, injected?"injected serial MADV failure":"serial_madvise: MADV_POPULATE_WRITE failure");
                pthread_mutex_lock(&e->mu); SLOT_TRANSITION_CHECKED(s,ASSIGNED,RECLAIMING); pthread_mutex_unlock(&e->mu);
                int prc=0; if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)soff,(off_t)slot_size)!=0) prc=errno;
                pthread_mutex_lock(&e->mu);
                if(prc==0){ SLOT_TRANSITION_CHECKED(s,RECLAIMING,FREE); s->generation++; s->prep_ok=0; s->prepared_before_assign=0; pthread_cond_broadcast(&e->cv_free); }
                else { SLOT_TRANSITION_CHECKED(s,RECLAIMING,QUARANTINED); /* reclamation failed; not acquirable; no FREE broadcast */ }
                pthread_mutex_unlock(&e->mu);
                if(prc!=0){ record_cleanup_error(e,prc,"reclamation after serial prep failure"); engine_fail(e,prc,"reclamation after serial prep failure"); }
                break;
            }
            atomic_fetch_add(&e->prepare_busy_ns[snode], p1-p0);
            atomic_fetch_add(&e->node_stat[snode].prep_ops,1); atomic_fetch_add(&e->node_stat[snode].prep_ns,(p1-p0)); atomic_fetch_add(&e->node_stat[snode].slots,1);
            atomic_fetch_add(&e->prepared_total_bytes, slot_size);
            pthread_mutex_lock(&e->mu); s->prep_ok=1; s->prep_end_ns=p1; s->prep_start_ns=p0; s->prepared_before_assign=1; pthread_mutex_unlock(&e->mu);
        }
        /* lazy mode: NO madvise; per-slot policy above; normal first-write faults during memcpy */
        /* pipeline mode: reader must not perform preparation */
        /* pipeline mode: input reader must not perform preparation (MADV_POPULATE_WRITE done by prep workers) */

        s->assign_ns=now_ns();
        if(was_ready){ atomic_fetch_add(&e->ready_at_assign,1); s->prepared_before_assign=1; atomic_fetch_add(&e->ready_after_arrival,0);}
        if(!was_ready && e->mode==2){ /* shouldn't happen */ }

        /* select staging buffer matching node (NUMA modes); uma_direct reads
           DIRECTLY into memfd destination, NO staging, NO memcpy. */
        unsigned char *staging=NULL; int uma_direct = (e->mode==3);
        if(!uma_direct){
            for(int si=0;si<e->num_nodes;si++){ if(e->staging[si].node==snode){ staging=e->staging[si].staging; break; } }
            if(!staging){ engine_fail(e,EIO,"no staging buffer for node"); break; }
        }

        /* ---- wait for input on stdin, read partials until slot full or EOF ---- */
        size_t total=0; int local_eof=0; int read_err=0;
        uint64_t input_off_assign;
        unsigned char *dst_base=(unsigned char*)e->map + soff;
        struct rusage ru0,ru1; if(uma_direct){ getrusage(RUSAGE_THREAD,&ru0); }
        uint64_t dr0=uma_direct?now_ns():0;
        while(total<slot_size && !local_eof){
            size_t got=0;
            /* uma_direct: read DIRECTLY into memfd dest; no staging; NOT read via memcpy */
            unsigned char *target = uma_direct ? (dst_base + total) : (staging + total);
            int rc=reader_read_full(e, target, slot_size-total, &got, &local_eof);
            total+=got;
            if(rc!=0){ read_err=1; engine_fail(e,rc,"input read error"); eof=1; break; }
            if(atomic_load(&e->stop)||atomic_load(&e->failed)){ read_err=1; eof=1; break; }
        }
        if(uma_direct){ uint64_t dr1=now_ns();
            atomic_fetch_add(&e->direct_receive_elapsed_ns, dr1-dr0); /* complete receive op incl poll/input-wait */
            /* direct-read faults are accumulated PER read() syscall in reader_read_full; not whole loop */
            (void)ru0; (void)ru1;
        }
        s->arrival_ns=now_ns();
        if(read_err){
            /* P1: on fatal read error, do NOT publish partial; discard +
               safely reclaim; break. Consumer drains published. */
            pthread_mutex_lock(&e->mu); SLOT_TRANSITION_CHECKED(s,ASSIGNED,RECLAIMING); pthread_mutex_unlock(&e->mu);
            int prc=0; if(!seam_has(e,"punch-hole")){ if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)soff,(off_t)slot_size)!=0) prc=errno; } else prc=EIO;
            pthread_mutex_lock(&e->mu);
            s->valid_len=0;
            if(prc==0){ SLOT_TRANSITION_CHECKED(s,RECLAIMING,FREE); s->generation++; pthread_cond_broadcast(&e->cv_free); }
            else { SLOT_TRANSITION_CHECKED(s,RECLAIMING,QUARANTINED); /* failed reclaim; not acquirable; no broadcast */ }
            pthread_mutex_unlock(&e->mu);
            if(prc!=0){ record_cleanup_error(e,prc,"reclamation after read error"); engine_fail(e,prc,"reclamation after read error"); }
            break;
        }
        if(total==0){
            /* empty final read must NOT publish a zero-byte data slot */
            if(local_eof) eof=1;
            /* reclaim empty slot without publishing; P2: do NOT ignore fallocate failure */
            pthread_mutex_lock(&e->mu); SLOT_TRANSITION_CHECKED(s,ASSIGNED,RECLAIMING); pthread_mutex_unlock(&e->mu);
            int prc=0;
            if(seam_has(e,"punch-hole")) prc=EIO;
            else if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)soff,(off_t)slot_size)!=0) prc=errno;
            pthread_mutex_lock(&e->mu);
            if(prc==0){ SLOT_TRANSITION_CHECKED(s,RECLAIMING,FREE); s->generation++; pthread_cond_broadcast(&e->cv_free); }  /* broadcast ONLY after success */
            else { SLOT_TRANSITION_CHECKED(s,RECLAIMING,QUARANTINED); /* failed reclaim; not acquirable; no broadcast */ }
            pthread_mutex_unlock(&e->mu);
            if(prc!=0){ engine_fail(e,prc,"reclamation/hole-punch failure on empty slot (no silent fallback)"); eof=1; }
            if(local_eof) eof=1; break;
        }
        if(local_eof) eof=1;

        /* verify generation still matches before copying */
        pthread_mutex_lock(&e->mu);
        int gen_ok = (s->generation==mygen) && (s->state==ASSIGNED);
        pthread_mutex_unlock(&e->mu);
        if(!gen_ok){ engine_fail(e,EIO,"stale generation before copy"); break; }

        /* assign actual global input offset (only now, actual bytes received) */
        input_off_assign = atomic_fetch_add(&e->total_received, total);
        s->input_off=input_off_assign; s->valid_len=total;

        /* ---- explicit memcpy staging -> destination; measure faults around copy ---- */
        pthread_mutex_lock(&e->mu); SLOT_TRANSITION_CHECKED(s,ASSIGNED,COPYING); s->copy_start_ns=now_ns(); pthread_mutex_unlock(&e->mu);
        /* independent input-side per-slot checksum (NOT counted in copy_ns/faults) */
        uint64_t k0=now_ns();
        /* uma_direct: source is the memfd dest (already read into); no staging */
        const unsigned char *csrc = uma_direct ? dst_base : staging;
        if(e->integrity){
            uint64_t cksum=14695981039346656037ULL; for(size_t k=0;k<total;k++){ cksum^=csrc[k]; cksum*=1099511628211ULL; } s->checksum=cksum;
            uint64_t cn=now_ns(); atomic_fetch_add(&e->checksum_ns, cn-k0); atomic_fetch_add(&e->input_checksum_ns, cn-k0); atomic_fetch_add(&e->input_checksum_ops,1);
        } else { s->checksum=0; /* diagnostic: no checksum loop; NOT reported as passed */ }
        unsigned char *dst=(unsigned char*)e->map + soff;
        if(uma_direct){
            /* direct stdin->memfd already done; NO staging->dest memcpy; distinct timing */
            atomic_fetch_add(&e->direct_ingest_bytes, total);
            atomic_fetch_add(&e->total_copied, total);   /* bytes committed into dest counted for reconciliation */
            atomic_fetch_add(&e->bytes_copied_lazy, total);
            if(seam_has(e,"copy-corrupt") && total>0){ dst[0]^=0xFF; if(!e->integrity) engine_fail(e,EIO,"injected copy corruption"); }
            pthread_mutex_lock(&e->mu); s->copy_end_ns=now_ns(); pthread_mutex_unlock(&e->mu);
        } else {
        /* P2: copy timer + thread faults around memcpy ONLY */
        struct rusage ru0,ru1; getrusage(RUSAGE_THREAD,&ru0);
        uint64_t c0=now_ns();
        memcpy(dst, staging, total);   /* explicit memcpy, NOT read-into-dest */
        uint64_t c1=now_ns();
        getrusage(RUSAGE_THREAD,&ru1);
        atomic_fetch_add(&e->staging_memcpy_ops,1); /* actual op count; NOT boolean */
        atomic_fetch_add(&e->staging_memcpy_ns, c1-c0); /* inside memcpy only */
        if(seam_has(e,"copy-corrupt") && total>0){ dst[0]^=0xFF; if(!e->integrity) engine_fail(e,EIO,"injected copy corruption"); }   /* injected copy corruption (NOT timed); consumer checksum detects */
        pthread_mutex_lock(&e->mu); s->copy_end_ns=now_ns(); pthread_mutex_unlock(&e->mu);
        atomic_fetch_add(&e->copy_ns, c1-c0);
        atomic_fetch_add(&e->total_copied, total);
        atomic_fetch_add(&e->reader_minflt, (unsigned long)(ru1.ru_minflt-ru0.ru_minflt));
        atomic_fetch_add(&e->reader_majflt, (unsigned long)(ru1.ru_majflt-ru0.ru_majflt));
        atomic_fetch_add(&e->memcpy_minflt, (unsigned long)(ru1.ru_minflt-ru0.ru_minflt));
        atomic_fetch_add(&e->memcpy_majflt, (unsigned long)(ru1.ru_majflt-ru0.ru_majflt));
        /* which bucket */
        int copied_prepared = s->prepared_before_assign;
        if(copied_prepared) atomic_fetch_add(&e->bytes_copied_prepared,total); else atomic_fetch_add(&e->bytes_copied_lazy,total);
        if(snode>=0){ atomic_fetch_add(&e->node_stat[snode].copied_bytes,total); atomic_fetch_add(&e->node_stat[snode].copy_ns,(c1-c0));
            atomic_fetch_add(&e->node_stat[snode].minflt,(unsigned long)(ru1.ru_minflt-ru0.ru_minflt));
            atomic_fetch_add(&e->node_stat[snode].majflt,(unsigned long)(ru1.ru_majflt-ru0.ru_majflt)); }
        }

        /* verify generation before publication; no publication before copy completion */
        pthread_mutex_lock(&e->mu);
        gen_ok = (s->generation==mygen) && (s->state==COPYING);
        if(gen_ok){
            SLOT_TRANSITION_CHECKED(s,COPYING,PUBLISHED); s->publish_ns=now_ns();
            /* enqueue ordered publish */
            e->pub_q[(e->pub_head + e->pub_n) % e->pub_cap]=s; e->pub_n++;
            atomic_fetch_add(&e->total_published, total);
            pthread_cond_signal(&e->cv_pub);
        }
        pthread_mutex_unlock(&e->mu);
        if(!gen_ok){ engine_fail(e,EIO,"stale generation before publication"); break; }
    }
    /* drain: signal consumer; on stop, don't strand */
    pthread_mutex_lock(&e->mu); pthread_cond_broadcast(&e->cv_pub); pthread_mutex_unlock(&e->mu);
    return NULL;
}

/* ---------- mapping ---------- */
static int setup_mapping(engine_t *e){
    long pg=sysconf(_SC_PAGESIZE); if(pg<=0)pg=4096;
    if(e->slot_size < (size_t)pg || (e->slot_size % (size_t)pg)!=0) return EINVAL;
    size_t ns=(size_t)e->num_slots;
    if(e->slot_size && ns > SIZE_MAX/e->slot_size) return EOVERFLOW;
    size_t total=ns*e->slot_size; if(total==0||total>SIZE_MAX/2) return EOVERFLOW;
    e->total_capacity=total;
    e->memfd=memfd_create("prefault_pipeline", MFD_CLOEXEC);
    if(e->memfd<0) return errno;
    if(ftruncate(e->memfd,(off_t)total)!=0) return errno;
    /* P1: guaranteed aligned virtual range WITHOUT shifting memfd file offset.
     * Reserve ANONYMOUS oversized (PROT_NONE); align inside; map memfd AT FILE
       OFFSET ZERO into aligned addr MAP_FIXED; keep prefix/suffix; slot0==off0. */
    size_t want_align = THP_DEFAULT_SLOT > (size_t)pg ? THP_DEFAULT_SLOT : (size_t)pg;
    if(want_align==0 || want_align%(size_t)pg!=0) return EINVAL;
    size_t reserve = total + want_align; if(reserve < total) return EOVERFLOW;
    void *resv=mmap(NULL, reserve, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if(resv==MAP_FAILED) return errno;
    uintptr_t base=(uintptr_t)resv; uintptr_t aligned=(base + want_align - 1) & ~(uintptr_t)(want_align-1);
    void *m=mmap((void*)aligned, total, PROT_READ|PROT_WRITE, MAP_SHARED|MAP_FIXED, e->memfd, 0);
    if(m==MAP_FAILED || (uintptr_t)m!=aligned){ munmap(resv,reserve); return errno?errno:EINVAL; }
    e->map=(unsigned char*)aligned; e->map_len=total; e->map_align=want_align;
    e->map_reserved_base=resv; e->map_reserved_len=reserve;
    if((uintptr_t)e->map % want_align !=0) return EINVAL;
    e->slots=calloc((size_t)e->num_slots,sizeof(slot_t)); if(!e->slots) return ENOMEM;
    int uma_flat=(e->mode==3); /* WO-NUMA-PREFAULT-UMA-DIRECT-BASELINE */
    for(int i=0;i<e->num_slots;i++){
        slot_t *sl=&e->slots[i]; sl->id=(uint64_t)i; sl->generation=0;
        sl->node = uma_flat ? -1 : e->nodes[i % e->num_nodes]; /* no synthetic node ownership in uma_direct */
        sl->offset=(size_t)i*e->slot_size; sl->capacity=e->slot_size; sl->state=FREE;
        pthread_mutex_init(&sl->mu,NULL); pthread_cond_init(&sl->cv,NULL);
        if(!uma_flat) mbind_range((unsigned char*)e->map + sl->offset, e->slot_size, sl->node);
    }
    e->pub_cap = e->num_slots + e->num_nodes + 4; e->pub_q=calloc((size_t)e->pub_cap,sizeof(slot_t*)); if(!e->pub_q) return ENOMEM;
    if(uma_flat){ e->staging=NULL; return 0; } /* no per-node staging; no set_mempolicy; no mbind */
    e->staging=calloc((size_t)e->num_nodes,sizeof(staging_t)); if(!e->staging) return ENOMEM;
    for(int i=0;i<e->num_nodes;i++){
        int node=e->nodes[i]; e->staging[i].node=node; e->staging[i].staging_capacity=e->slot_size;
        e->staging[i].staging=mmap(NULL, e->slot_size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1,0);
        if(e->staging[i].staging==MAP_FAILED) return ENOMEM;
        int prc=set_thread_policy_node(node,NULL); e->staging[i].staging_policy_ok=(prc==0); e->staging[i].staging_errno=prc;
        if(prc!=0) return prc;
        memset(e->staging[i].staging,0,e->slot_size);
    }
    return 0;
}

/* ---------- run ---------- *//* ---------- run ---------- */
static int run(engine_t *e){
    int rc=0; int created_prep=0; int created_consumer=0; int created_reader=0;
    int total_workers=0;
    if(e->mode==2){
        /* CORRECTIONS-6 P2: bounded checked multiply; dynamic records; no fixed 4096 */
        if(e->num_nodes<1 || e->workers_per_node<1){ engine_fail(e,EINVAL,"invalid worker count"); rc=EINVAL; goto shutdown; }
        if((size_t)e->workers_per_node > ((size_t)INT_MAX)/(size_t)e->num_nodes){ engine_fail(e,EOVERFLOW,"worker count overflow"); rc=EOVERFLOW; goto shutdown; }
        total_workers=e->num_nodes*e->workers_per_node;
        if((size_t)total_workers > SIZE_MAX/sizeof(prep_worker_rec_t)){ engine_fail(e,EOVERFLOW,"worker records overflow"); rc=EOVERFLOW; goto shutdown; }
    }
    e->num_prep=total_workers;
    atomic_store(&e->num_prep_started,0);
    if(total_workers>0){
        e->prep_threads=calloc((size_t)total_workers,sizeof(pthread_t));
        if(!e->prep_threads){ engine_fail(e,ENOMEM,"prep thread alloc"); rc=ENOMEM; goto shutdown; }
        e->prep_recs=calloc((size_t)total_workers,sizeof(prep_worker_rec_t));
        if(!e->prep_recs){ engine_fail(e,ENOMEM,"prep record alloc"); rc=ENOMEM; goto shutdown; }
        for(int i=0;i<total_workers;i++){ e->prep_recs[i].node=e->nodes[i % e->num_nodes]; e->prep_recs[i].selected_cpu=-1; e->prep_recs[i].effective_mempolicy=0; }
        for(int i=0;i<total_workers;i++){
            prep_arg_t *pa=calloc(1,sizeof(prep_arg_t)); if(!pa){ engine_fail(e,ENOMEM,"prep arg alloc"); rc=ENOMEM; goto shutdown; }
            pa->e=e; pa->node=e->nodes[i % e->num_nodes]; pa->worker_idx=i;
            if(seam_has(e,"no-worker-create")){ engine_fail(e,EAGAIN,"injected worker creation failure"); free(pa); rc=EAGAIN; goto shutdown; }
            if(seam_has(e,"no-worker-create-nth") && i>=1){ engine_fail(e,EAGAIN,"injected worker creation failure (nth)"); free(pa); rc=EAGAIN; goto shutdown; }
            uint64_t __tc0=now_ns(); int __pcre=pthread_create(&e->prep_threads[i],NULL,prep_thread,pa); atomic_fetch_add(&e->thread_create_ns,now_ns()-__tc0); if(__pcre!=0){ engine_fail(e,EAGAIN,"preparation worker creation failure"); free(pa); rc=EAGAIN; goto shutdown; }
            e->prep_recs[i].created=1; created_prep=i+1;
        }
    }
    uint64_t __tc0=now_ns(); int __pcre=pthread_create(&e->consumer_tid,NULL,consumer_thread,e); atomic_fetch_add(&e->thread_create_ns,now_ns()-__tc0); if(__pcre!=0){ engine_fail(e,EAGAIN,"consumer thread creation failure"); rc=EAGAIN; goto shutdown; }
    created_consumer=1;
    /* WO-NUMA-PREFAULT-UMA-DIRECT-BASELINE: uma_direct does NOT pin / set policy / mbind;
       ordinary inherited process affinity + default memory policy. */
    if(e->mode!=3){
    { int rch=-1; cpu_set_t imask; CPU_ZERO(&imask); int prc = seam_has(e,"reader-affinity") ? EPERM : pin_to_node(e->nodes[0],&rch,&imask); if(prc!=0){ engine_fail(e,prc,"reader CPU affinity failure"); rc=prc; goto shutdown; }
      atomic_store(&e->reader_affinity_cpu_count,CPU_COUNT(&imask)); e->reader_affinity_mask=imask;
      atomic_store(&e->reader_selected_node,e->nodes[0]); atomic_store(&e->reader_selected_cpu,rch); }
    { int reff=0; int mrc = seam_has(e,"reader-mempolicy") ? EPERM : set_thread_policy_node(e->nodes[0],&reff); if(mrc!=0){ engine_fail(e,mrc,"reader memory-policy setup failure"); rc=mrc; goto shutdown; }
      atomic_store(&e->reader_effective_policy,reff); }
    } else { atomic_store(&e->reader_selected_node,-1); atomic_store(&e->reader_selected_cpu,-1); atomic_store(&e->reader_effective_policy,0); }
    uint64_t __rtc0=now_ns(); int __rpre=0; int __no=seam_has(e,"reader-no-create");
    if(!__no){ __rpre=pthread_create(&e->reader_tid,NULL,reader_thread,e); }
    atomic_fetch_add(&e->thread_create_ns,now_ns()-__rtc0); if(__no || __rpre!=0){ engine_fail(e,EAGAIN,"reader thread creation failure"); rc=EAGAIN; goto shutdown; }
    created_reader=1;
    uint64_t __j0=now_ns(); pthread_join(e->reader_tid,NULL); atomic_fetch_add(&e->thread_join_ns,now_ns()-__j0); created_reader=0;
    atomic_store(&e->reader_done,1);
    pthread_mutex_lock(&e->mu); pthread_cond_broadcast(&e->cv_pub); pthread_mutex_unlock(&e->mu);
shutdown:
    /* P1-2: no further publication can occur; reader_done unconditional even
       if reader was never created; consumer can drain + exit (no hang). */
    atomic_store(&e->reader_done,1);
    pthread_mutex_lock(&e->mu); engine_stop_wake(e); pthread_mutex_unlock(&e->mu); /* CORRECTIONS-7 */
    if(created_reader){ uint64_t __j0=now_ns(); pthread_join(e->reader_tid,NULL); atomic_fetch_add(&e->thread_join_ns,now_ns()-__j0); }
    if(created_consumer){ uint64_t __j0=now_ns(); pthread_join(e->consumer_tid,NULL); atomic_fetch_add(&e->thread_join_ns,now_ns()-__j0); }
    for(int i=0;i<created_prep;i++){ pthread_mutex_lock(&e->mu); pthread_cond_broadcast(&e->cv_free); pthread_mutex_unlock(&e->mu); uint64_t __j0=now_ns(); pthread_join(e->prep_threads[i],NULL); atomic_fetch_add(&e->thread_join_ns,now_ns()-__j0); }
    if(atomic_load(&e->failed)) return e->failed_errno?e->failed_errno:(rc?rc:EIO);
    return rc;
}

/* ---------- output ---------- */

static int cmp_iv(const void *a, const void *b){ const interval_t *x=a,*y=b; if(x->t0<y->t0)return -1; if(x->t0>y->t0)return 1; return 0; }
static uint64_t merged_len(interval_t *v, size_t n){
    if(n==0) return 0; interval_t *tmp=malloc(n*sizeof(interval_t)); if(!tmp) return 0; memcpy(tmp,v,n*sizeof(interval_t)); qsort(tmp,n,sizeof(interval_t),cmp_iv);
    uint64_t total=0; uint64_t cs=tmp[0].t0, ce=tmp[0].t1;
    for(size_t i=1;i<n;i++){ if(tmp[i].t0>ce){ total+=ce-cs; cs=tmp[i].t0; ce=tmp[i].t1; } else if(tmp[i].t1>ce) ce=tmp[i].t1; }
    total+=ce-cs; free(tmp); return total;
}
static size_t merged_build(interval_t *v, size_t n, interval_t *out){
    if(n==0) return 0; qsort(v,n,sizeof(interval_t),cmp_iv); size_t m=0; out[0]=v[0];
    for(size_t i=1;i<n;i++){ if(v[i].t0>out[m].t1){ out[++m]=v[i]; } else if(v[i].t1>out[m].t1) out[m].t1=v[i].t1; }
    return m+1;
}
static uint64_t intersect_len(const interval_t *a, size_t na, const interval_t *b, size_t nb){
    size_t i=0,j=0; uint64_t total=0;
    while(i<na && j<nb){ uint64_t lo=a[i].t0>b[j].t0?a[i].t0:b[j].t0; uint64_t hi=a[i].t1<b[j].t1?a[i].t1:b[j].t1; if(hi>lo) total+=hi-lo;
        if(a[i].t1<b[j].t1)i++; else j++; } return total;
}
static uint64_t summed_overlap(interval_t *prep, size_t np, interval_t *wait_merged, size_t nw){
    uint64_t total=0; for(size_t i=0;i<np;i++){ interval_t one=prep[i]; total+=intersect_len(&one,1,wait_merged,nw); } return total;
}
static void mask_to_hex(const cpu_set_t *m, char *out, size_t outlen){
    /* little-endian hex of CPU_SETSIZE bits; chunk 32-bit words */
    size_t need=(CPU_SETSIZE/32)*9+2; if(outlen<need){ if(outlen)out[0]=0; return; }
    char *w=out; *w=0;
    for(int word=0; word<(int)(CPU_SETSIZE/32); word++){
        unsigned v=0; for(int bit=0;bit<32;bit++){ int c=word*32+bit; if(c<CPU_SETSIZE && CPU_ISSET(c,m)) v|=1u<<bit; }
        w+=sprintf(w,"%08x",v);
    }
}
static void emit_json(engine_t *e, FILE *out, uint64_t elapsed_ns, int rc, const char *mode_name){
    pthread_mutex_lock(&e->mu);
    uint64_t total_received=atomic_load(&e->total_received), total_copied=atomic_load(&e->total_copied);
    uint64_t total_published=atomic_load(&e->total_published), total_consumed=atomic_load(&e->total_consumed);
    pthread_mutex_unlock(&e->mu);
    double wall=elapsed_ns/1e9; double bps = wall>0 ? total_consumed/wall : 0.0;
    /* overlap measurement: summed worker-time overlapping input-wait vs union wall */
    uint64_t summed_overlap_ns=0, union_wall_ns=0, wait_union_ns=0, prep_union_ns=0;
    pthread_mutex_lock(&e->mu);
    {
        size_t np=e->prep_iv_n, nw=e->wait_iv_n;
        interval_t *prep_copy=calloc(np?np:1,sizeof(interval_t)); interval_t *wait_copy=calloc(nw?nw:1,sizeof(interval_t));
        interval_t *wmerged=calloc(nw?nw:1,sizeof(interval_t)); interval_t *pmerged=calloc(np?np:1,sizeof(interval_t));
        if(prep_copy&&wait_copy&&wmerged&&pmerged){
            if(np) memcpy(prep_copy,e->prep_iv,np*sizeof(interval_t)); if(nw) memcpy(wait_copy,e->wait_iv,nw*sizeof(interval_t));
            size_t nwm=merged_build(wait_copy,nw,wmerged); size_t npm=merged_build(prep_copy,np,pmerged);
            wait_union_ns=merged_len(e->wait_iv,nw); prep_union_ns=merged_len(e->prep_iv,np);
            if(np) memcpy(prep_copy,e->prep_iv,np*sizeof(interval_t)); /* prep_copy restored */
            summed_overlap_ns=summed_overlap(prep_copy,np,wmerged,nwm);
            union_wall_ns=intersect_len(wmerged,nwm,pmerged,npm);
        }
        free(prep_copy);free(wait_copy);free(wmerged);free(pmerged);
    }
    pthread_mutex_unlock(&e->mu);
    uint64_t prep_total=0, prep_ns_total=0, prep_ops=0, prep_fail=0;
    fprintf(out,"{\n");
    int __uma = (e->mode==3);
    fprintf(out," \"mode\": \"%s\", \"layout\": \"%s\",\n", mode_name, __uma?"uma_flat":"numa_sharded");
    fprintf(out," \"numa_placement_applicable\": %s, \"numa_policy_calls\": %d, \"numa_affinity_ops\": %d, \"numa_mbind_calls\": %d, \"numa_madvise_calls\": %d,\n",
        __uma?"false":"true", atomic_load(&g_numa_policy_calls), atomic_load(&g_numa_affinity_ops), atomic_load(&g_numa_mbind_calls), atomic_load(&g_numa_madvise_calls));
    { int __nstaging = (!__uma && e->staging) ? e->num_nodes : 0;
      fprintf(out," \"numa_staging_buffers\": %d, \"numa_prep_workers\": %d, \"numa_layout\": %s,\n", __nstaging, e->num_prep, __uma?"false":"true");
      fprintf(out," \"direct_ingest_bytes\": %llu, \"direct_read_syscall_ns\": %llu, \"direct_receive_elapsed_ns\": %llu, \"staging_memcpy_ops\": %llu,\n",
          (unsigned long long)atomic_load(&e->direct_ingest_bytes), (unsigned long long)atomic_load(&e->direct_read_syscall_ns),
          (unsigned long long)atomic_load(&e->direct_receive_elapsed_ns), (unsigned long long)atomic_load(&e->staging_memcpy_ops)); }
    fprintf(out," \"rc\": %d, \"failed\": %s, \"failed_errno\": %d, \"fail_msg\": \"%s\",\n", rc, atomic_load(&e->failed)?"true":"false", e->failed_errno, e->fail_msg);
    fprintf(out," \"cleanup_errno\": %d, \"cleanup_msg\": \"%s\",\n", e->cleanup_errno, e->cleanup_msg);
    fprintf(out," \"slot_size\": %zu, \"slots_per_node\": %d, \"num_nodes\": %d, \"num_slots\": %d,\n", e->slot_size, e->slots_per_node, e->num_nodes, e->num_slots);
    fprintf(out," \"total_reserved_capacity\": %zu, \"map_len\": %zu, \"map_base_alignment\": %zu,\n", e->total_capacity, e->map_len, e->map_align);
    fprintf(out," \"page_size\": %ld, \"memfd\": %d,\n", sysconf(_SC_PAGESIZE), e->memfd);
    fprintf(out," \"nodes\": [");
    for(int i=0;i<e->num_nodes;i++) fprintf(out,"%s%d", i?",":"", e->nodes[i]); fprintf(out,"],\n");
    /* accounting separation */
    fprintf(out," \"total_received\": %llu, \"total_copied\": %llu, \"total_published\": %llu, \"total_consumed\": %llu,\n",
        (unsigned long long)total_received,(unsigned long long)total_copied,(unsigned long long)total_published,(unsigned long long)total_consumed);
    /* P2: actual reserved/preparing (not full ring); bytes + slots; total_reserved_capacity (bounded) separate; not duplicated */
    { int actual=0; for(int i=0;i<e->num_slots;i++){ slot_state_t st=e->slots[i].state; if(st==RESERVED||st==PREPARING||st==ASSIGNED||st==COPYING) actual++; }
      fprintf(out," \"total_reserved\": %d, \"reserved_preparing_capacity\": %zu, \"slots_reserved_or_preparing\": %d,\n",
          actual, (size_t)actual*e->slot_size, actual); }
    fprintf(out," \"wall_seconds\": %.9f, \"effective_ingest_bytes_per_sec\": %.3f, \"slots_completed\": %llu,\n", wall, bps, (unsigned long long)atomic_load(&e->slots_completed));
    /* overlap */
    fprintf(out," \"input_wait_ns\": %llu, \"slot_wait_ns\": %llu, \"copy_ns\": %llu,\n",
        (unsigned long long)atomic_load(&e->input_wait_ns),(unsigned long long)atomic_load(&e->slot_wait_ns),(unsigned long long)atomic_load(&e->copy_ns));
    uint64_t prep_busy=0; for(int i=0;i<e->num_nodes;i++) prep_busy+=atomic_load(&e->prepare_busy_ns[i]);
    fprintf(out," \"preparation_worker_busy_ns\": %llu, \"overlap_summed_worker_ns\": %llu, \"overlap_union_wall_ns\": %llu, \"wait_union_ns\": %llu, \"prep_union_ns\": %llu, \"prep_completed_during_input_wait\": %llu, \"reader_no_prepared_count\": %llu,\n",
        (unsigned long long)prep_busy,(unsigned long long)summed_overlap_ns,(unsigned long long)union_wall_ns,(unsigned long long)wait_union_ns,(unsigned long long)prep_union_ns,(unsigned long long)atomic_load(&e->prep_completed_during_input_wait),(unsigned long long)atomic_load(&e->no_prepared_count));
    /* prepared coverage */
    uint64_t prepared_total=atomic_load(&e->prepared_total_bytes);
    fprintf(out," \"prepared_total_bytes\": %llu, \"prepared_destination_bytes\": %llu, \"prepared_ratio\": %.6f,\n",
        (unsigned long long)prepared_total,(unsigned long long)atomic_load(&e->bytes_copied_prepared),
        total_received? (double)atomic_load(&e->bytes_copied_prepared)/(double)total_received : 0.0);
    fprintf(out," \"bytes_copied_lazy\": %llu, \"bytes_copied_prepared\": %llu, \"ready_at_assign\": %llu, \"ready_after_arrival\": %llu,\n",
        (unsigned long long)atomic_load(&e->bytes_copied_lazy),(unsigned long long)atomic_load(&e->bytes_copied_prepared),
        (unsigned long long)atomic_load(&e->ready_at_assign),(unsigned long long)atomic_load(&e->ready_after_arrival));
    /* copy faults */
    fprintf(out," \"direct_read_minor_faults\": %llu, \"direct_read_major_faults\": %llu, \"memcpy_minor_faults\": %llu, \"memcpy_major_faults\": %llu,\n",
        (unsigned long long)atomic_load(&e->direct_read_minflt),(unsigned long long)atomic_load(&e->direct_read_majflt),
        (unsigned long long)atomic_load(&e->memcpy_minflt),(unsigned long long)atomic_load(&e->memcpy_majflt));
    fprintf(out," \"copy_minor_faults\": %llu, \"copy_major_faults\": %llu, \"reader_minor_faults\": %llu, \"reader_major_faults\": %llu,\n",
        (unsigned long long)atomic_load(&e->memcpy_minflt),(unsigned long long)atomic_load(&e->memcpy_majflt),
        (unsigned long long)atomic_load(&e->reader_minflt),(unsigned long long)atomic_load(&e->reader_majflt));
    /* per-node */
    /* CORRECTIONS-6 P2 per-worker + reader provenance (actual, per-worker;
       reader can migrate; not last-writer-per-node-only) */
    { char rm[8192]; mask_to_hex(&e->reader_affinity_mask, rm, sizeof rm);
      fprintf(out," \"reader\": {\"node\": %d, \"observed_cpu\": %d, \"selected_cpu\": %d, \"effective_mempolicy\": %d, \"affinity_mask_captured\": %d, \"numa_applicable\": %s, \"affinity_cpu_count\": %d, \"effective_cpu_mask_hex\": \"%s\", \"observed_cpu_note\": \"sampled-not-permanent-singleton\"},\n",
          atomic_load(&e->reader_selected_node), atomic_load(&e->reader_selected_cpu), atomic_load(&e->reader_selected_cpu), atomic_load(&e->reader_effective_policy), g_original_cpuset_known, __uma?"false":"true", atomic_load(&e->reader_affinity_cpu_count), rm); }
    fprintf(out," \"reader_per_node\": [\n");
    if(!__uma){
        for(int i=0;i<e->num_nodes;i++){
            reader_node_obs_t *ro=e->reader_obs?&e->reader_obs[i]:NULL;
            char rm[8192]; mask_to_hex(ro?&ro->affinity_mask:NULL, rm, sizeof rm); if(!ro){ rm[0]=0; }
            fprintf(out,"  {\"node\": %d, \"observed\": %d, \"observed_cpu\": %d, \"selected_cpu\": %d, \"affinity_cpu_count\": %d, \"effective_cpu_mask_hex\": \"%s\", \"effective_mempolicy\": %d, \"slots\": %lu}%s\n",
                e->nodes[i], ro?ro->observed:0, ro?ro->observed_cpu:-1, ro?ro->selected_cpu:-1, ro?ro->affinity_cpu_count:0, rm, ro?ro->effective_mempolicy:0, ro?ro->slots:0UL, i<e->num_nodes-1?",":"");
        }
    }
    fprintf(out," ],\n");
    fprintf(out," \"num_prep\": %d, \"num_prep_started\": %d,\n", e->num_prep, atomic_load(&e->num_prep_started));
    fprintf(out," \"prep_workers\": [\n");
    for(int i=0;i<e->num_prep;i++){ prep_worker_rec_t *w=e->prep_recs?&e->prep_recs[i]:NULL;
        { char wm[8192]; mask_to_hex(w?&w->affinity_mask:NULL, wm, sizeof wm); if(!w){ wm[0]=0; }
          fprintf(out,"  {\"worker_idx\": %d, \"created\": %d, \"started\": %d, \"valid\": %d, \"finished\": %d, \"node\": %d, \"observed_cpu\": %d, \"selected_cpu\": %d, \"affinity_cpu_count\": %d, \"effective_cpu_mask_hex\": \"%s\", \"effective_mempolicy\": %d}%s\n",
            i, w?w->created:0, w?w->started:0, w?w->valid:0, w?w->finished:0, w?w->node:-1, w?w->observed_cpu:-1, w?w->selected_cpu:-1, w?w->affinity_cpu_count:0, wm, w?w->effective_mempolicy:0, i<e->num_prep-1?",":""); } }
    fprintf(out," ],\n");
    fprintf(out," \"per_node_not_applicable\": %s,\n", __uma?"true":"false");
    fprintf(out," \"per_node\": [\n");
    for(int i=0;i<e->num_nodes;i++){ if(__uma) break;
        int node=e->nodes[i]; node_stat_t *ns=&e->node_stat[node];
        prep_total+=atomic_load(&ns->prep_ns); prep_ops+=atomic_load(&ns->prep_ops); prep_fail+=atomic_load(&ns->prep_fail);
        /* bytes per node + slots per node */
        uint64_t node_bytes=atomic_load(&ns->bytes);
        fprintf(out,"  {\"node\": %d, \"slots\": %llu, \"bytes\": %llu, \"prep_ops\": %llu, \"prep_ns\": %llu, \"prep_fail\": %llu,\n",
            node,(unsigned long long)atomic_load(&ns->slots),(unsigned long long)node_bytes,(unsigned long long)atomic_load(&ns->prep_ops),(unsigned long long)atomic_load(&ns->prep_ns),(unsigned long long)atomic_load(&ns->prep_fail));
        fprintf(out,"   \"prep_throughput_bps\": %.3f, \"prepared_busy_ns\": %llu,\n",
            ns->prep_ns? (double)(atomic_load(&ns->prep_ops)*e->slot_size)/(atomic_load(&ns->prep_ns)/1e9):0.0, (unsigned long long)atomic_load(&e->prepare_busy_ns[node]));
        fprintf(out,"   \"copied_bytes\": %llu, \"copy_ns\": %llu, \"copy_minflt\": %llu, \"copy_majflt\": %llu,\n",
            (unsigned long long)atomic_load(&ns->copied_bytes),(unsigned long long)atomic_load(&ns->copy_ns),(unsigned long long)atomic_load(&ns->minflt),(unsigned long long)atomic_load(&ns->majflt));
        fprintf(out,"   \"placement_samples\": %llu, \"placed_on_node\": %llu, \"placed_other\": %llu, \"placed_unknown\": %llu, \"placement_ns\": %llu,\n",
            (unsigned long long)atomic_load(&ns->placement_samples),(unsigned long long)atomic_load(&ns->placed_on_node),(unsigned long long)atomic_load(&ns->placed_other),(unsigned long long)atomic_load(&ns->placed_unknown),(unsigned long long)atomic_load(&ns->placement_ns));
        /* P2: actual effective policy per node + worker */ fprintf(out,"   \"effective_mempolicy\": %d}\n", atomic_load(&g_effective_policy[node]));
        if(i<e->num_nodes-1) fprintf(out,",\n");
    }
    fprintf(out," ],\n");
    fprintf(out," \"total_prep_ns\": %llu, \"total_prep_ops\": %llu, \"total_prep_fail\": %llu,\n",
        (unsigned long long)prep_total,(unsigned long long)prep_ops,(unsigned long long)prep_fail);
    /* WO-STEADY-STATE-AND-INSTRUMENTATION-COST: integrity mode + hot-path scope metrics (monotonic; operation-bracketed; not summed as wall) */
    fprintf(out," \"integrity_mode\": \"%s\", \"byte_integrity_checks\": %d, \"checksums_enabled\": %d,\n", e->integrity?"full":"diagnostic", e->integrity, e->integrity);
    fprintf(out," \"input_checksum_ns\": %llu, \"input_checksum_ops\": %llu, \"checksum_ns\": %llu,\n",
        (unsigned long long)atomic_load(&e->input_checksum_ns),(unsigned long long)atomic_load(&e->input_checksum_ops),(unsigned long long)atomic_load(&e->checksum_ns));
    fprintf(out," \"consumer_slot_checksum_ns\": %llu, \"consumer_slot_checksum_ops\": %llu, \"consumer_stream_checksum_ns\": %llu, \"consumer_stream_checksum_ops\": %llu,\n",
        (unsigned long long)atomic_load(&e->consumer_slot_checksum_ns),(unsigned long long)atomic_load(&e->consumer_slot_checksum_ops),
        (unsigned long long)atomic_load(&e->consumer_stream_checksum_ns),(unsigned long long)atomic_load(&e->consumer_stream_checksum_ops));
    fprintf(out," \"hole_punch_ops_success\": %llu, \"hole_punch_ns_success\": %llu, \"hole_punch_fail_count\": %llu, \"hole_punch_ns_fail\": %llu,\n",
        (unsigned long long)atomic_load(&e->hole_punch_ops_success),(unsigned long long)atomic_load(&e->hole_punch_ns_success),
        (unsigned long long)atomic_load(&e->hole_punch_fail_count),(unsigned long long)atomic_load(&e->hole_punch_ns_fail));
    fprintf(out," \"staging_memcpy_ns\": %llu,\n", (unsigned long long)atomic_load(&e->staging_memcpy_ns));
    fprintf(out," \"thread_create_ns\": %llu, \"thread_join_ns\": %llu,\n",
        (unsigned long long)atomic_load(&e->thread_create_ns),(unsigned long long)atomic_load(&e->thread_join_ns));
    /* slot state snapshot */
    int freec=0,ready=0,quar=0; for(int i=0;i<e->num_slots;i++){ if(e->slots[i].state==FREE)freec++; if(e->slots[i].state==READY)ready++; if(e->slots[i].state==QUARANTINED)quar++; }
fprintf(out," \"slots_free\": %d, \"slots_ready\": %d, \"slots_quarantined\": %d, \"consumed_stream_fnv1a\": %llu, \"consumed_stream_checksum_enabled\": %d\n",
        freec, ready, quar, e->integrity?(unsigned long long)atomic_load(&e->consumed_stream_fnv1a):0ULL, e->integrity); /* num_slots emitted once in mapping block */
    fprintf(out,"}\n");
}

int main(int argc, char **argv){
    engine_t e; memset(&e,0,sizeof e); /* zero non-atomic fields; atomics explicitly init'd below */
    e.mode=2; e.slot_size=THP_DEFAULT_SLOT; e.slots_per_node=2; e.workers_per_node=1; e.integrity=1;
    e.num_nodes=0; e.consumer_delay_ns=0; e.placement_sampling=0; e.seam=NULL; e.json_out=NULL;
    engine_init_atomics(&e); /* CORRECTIONS-7: explicit atomic_init for EVERY atomic */
    pthread_mutex_init(&e.mu,NULL); pthread_cond_init(&e.cv_ready,NULL); pthread_cond_init(&e.cv_free,NULL); pthread_cond_init(&e.cv_pub,NULL); pthread_cond_init(&e.cv_done,NULL);
    const char *mode="pipeline_madvise";
    const char *nodelist=NULL;
    for(int i=1;i<argc;i++){
        const char *a=argv[i];
        #define NEXT() (i+1<argc?argv[++i]:"")
        if(!strcmp(a,"--mode")){ mode=NEXT(); }
        else if(!strcmp(a,"--slot-size")){ e.slot_size=strtoul(NEXT(),NULL,0); }
        else if(!strcmp(a,"--slots-per-node")){ e.slots_per_node=atoi(NEXT()); }
        else if(!strcmp(a,"--total-slots")){ e.total_slots=atoi(NEXT()); }
        else if(!strcmp(a,"--workers-per-node")){ e.workers_per_node=atoi(NEXT()); }
        else if(!strcmp(a,"--nodes")){ nodelist=NEXT(); }
        else if(!strcmp(a,"--consumer-delay-ns")){ e.consumer_delay_ns=atol(NEXT()); }
        else if(!strcmp(a,"--placement-sampling")){ e.placement_sampling=1; }
        else if(!strcmp(a,"--seam")){ e.seam=NEXT(); }
        else if(!strcmp(a,"--json-out")){ e.json_out=NEXT(); }
        else if(!strcmp(a,"--integrity-mode")){ const char *im=NEXT(); e.integrity = !strcmp(im,"diagnostic")?0:1; if(strcmp(im,"full")&&strcmp(im,"diagnostic")){ fprintf(stderr,"bad --integrity-mode\n"); return 2; } }
        else { fprintf(stderr,"unknown arg %s\n",a); return 2; }
    }
    if(!strcmp(mode,"lazy")) e.mode=0; else if(!strcmp(mode,"serial_madvise")) e.mode=1; else if(!strcmp(mode,"pipeline_madvise")) e.mode=2; else if(!strcmp(mode,"uma_direct")) e.mode=3; else { fprintf(stderr,"bad mode\n"); return 2; }
    /* topology / sparse node ids */
    if(e.mode==3){ e.num_nodes=1; e.nodes[0]=0; } /* uma_direct: single global pool; ignore --nodes; no fake ids */
    else {
    if(nodelist){ e.num_nodes=parse_node_list(nodelist,e.nodes,MAX_NODES); if(e.num_nodes<=0){fprintf(stderr,"bad --nodes\n");return 2;} }
    else { e.num_nodes=discover_online_nodes(e.nodes,MAX_NODES); if(e.num_nodes<=0){ e.nodes[0]=0; e.num_nodes=1; } }
    /* CORRECTIONS-7 P2: dedupe + sort actual node list */
    e.num_nodes=normalize_nodes(e.nodes,e.num_nodes); if(e.num_nodes<=0){fprintf(stderr,"no nodes\n");return 2;}
    }
    /* validation: slot size page-aligned; slots per node; total capacity; overflow */
    long pg=sysconf(_SC_PAGESIZE); if(pg<=0)pg=4096;
    if(e.slot_size==0 || e.slot_size%(size_t)pg!=0){ fprintf(stderr,"slot_size must be page-aligned nonzero\n"); return 2; }
    if(e.slots_per_node<1){ fprintf(stderr,"slots_per_node must be >=1\n"); return 2; }
    if(e.workers_per_node<1){ fprintf(stderr,"workers_per_node must be >=1\n"); return 2; }
    if(e.mode==3){
        /* WO-NUMA-PREFAULT-UMA-DIRECT-BASELINE: explicit total global slot count */
        e.num_slots = e.total_slots>0 ? e.total_slots : e.slots_per_node; /* default: total==slots_per_node flat */
    } else {
    /* CORRECTIONS-7 P2: checked multiply BEFORE multiplying; no signed overflow */
    if((size_t)e.slots_per_node > ((size_t)INT_MAX)/(size_t)e.num_nodes){ fprintf(stderr,"slot count overflow\n"); return 2; }
    e.num_slots = e.num_nodes * e.slots_per_node;
    }
    if(e.num_slots<1){ fprintf(stderr,"no slots\n"); return 2; }
    if((size_t)e.num_slots > SIZE_MAX / e.slot_size){ fprintf(stderr,"capacity overflow\n"); return 2; }

    /* P1-1: capture ORIGINAL allowed CPU mask before ANY pinning (NUMA modes);
       uma_direct does NOT pin; no sched_*affinity op. */
    if(e.mode!=3){ CPU_ZERO(&g_original_cpuset); if(sched_getaffinity(0,sizeof g_original_cpuset,&g_original_cpuset)==0) g_original_cpuset_known=1; }
    /* CORRECTIONS-6 P2: per-node reader observation array */
    e.reader_obs=calloc((size_t)e.num_nodes,sizeof(reader_node_obs_t));
    if(!e.reader_obs){ fprintf(stderr,"reader obs alloc failed\n"); return 1; }
    int mrc=setup_mapping(&e); if(mrc!=0){ fprintf(stderr,"mapping setup failed errno=%d\n",mrc); free(e.reader_obs); return 1; }
    uint64_t t0=now_ns();
    int rc=run(&e);
    uint64_t t1=now_ns();
    /* verify no slot left in-flight; every reserved slot accounted for */
    int leftover=0; for(int i=0;i<e.num_slots;i++){ slot_state_t st=e.slots[i].state; if(st!=FREE&&st!=READY){leftover++;} }
    if(leftover>0 && rc==0){ rc=EIO; engine_fail(&e,EIO,"slot left in-flight at shutdown"); }
    /* consistency: totals */
    uint64_t tr=atomic_load(&e.total_received), tc=atomic_load(&e.total_copied), tp=atomic_load(&e.total_published), tcons=atomic_load(&e.total_consumed);
    if(rc==0 && !(tr==tc && tc==tp && tp==tcons)){ rc=EIO; engine_fail(&e,EIO,"accounting mismatch received!=copied!=published!=consumed"); }
    FILE *out=stdout;
    if(e.json_out){ out=fopen(e.json_out,"w"); if(!out){ fprintf(stderr,"cannot open json-out\n"); out=stdout; } }
    emit_json(&e,out,t1-t0,rc,mode);
    if(out!=stdout) fclose(out);
    /* cleanup (LSan-clean) */
    for(int i=0;i<e.num_slots;i++){ pthread_mutex_destroy(&e.slots[i].mu); pthread_cond_destroy(&e.slots[i].cv); }
    for(int i=0;i<e.num_nodes;i++){ if(e.staging && e.staging[i].staging && e.staging[i].staging!=MAP_FAILED) munmap(e.staging[i].staging, e.staging[i].staging_capacity); }
    if(e.map_reserved_base && e.map_reserved_len) munmap(e.map_reserved_base, e.map_reserved_len);
    if(e.memfd>=0) close(e.memfd);
    free(e.slots); free(e.pub_q); free(e.staging); free(e.prep_threads); free(e.prep_recs); free(e.reader_obs);
    free(e.prep_iv); free(e.wait_iv);
    pthread_mutex_destroy(&e.mu); pthread_cond_destroy(&e.cv_ready); pthread_cond_destroy(&e.cv_free); pthread_cond_destroy(&e.cv_pub); pthread_cond_destroy(&e.cv_done);
    return rc?1:0;
}
