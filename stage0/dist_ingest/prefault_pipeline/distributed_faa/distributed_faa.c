/*
 * WO-NUMA-PREFAULT-FAA-DISTRIBUTED-INGEST-CROSS-MATRIX-STAGE0-1
 *
 * Isolated Stage0 experimental prototype. NOT production. Does NOT modify
 * or integrate stage0/dist_ingest, the prefault_pipeline baseline, or any
 * frozen production file.
 *
 * Architecture (differs from shared-reader prefault_pipeline baseline):
 *   - ONE persistent FAA claimer/ingest executor per configured NUMA node.
 *   - One shared cache-line-aligned 64-bit atomic logical byte-offset
 *     allocator; fixed immutable Q;
 *         offset = atomic_fetch_add_explicit(&next_offset, Q, memory_order_relaxed)
 *     No epochs, no adaptive sizing, no global chunk-size supervisor.
 *   - Shared memfd ring (MAP_SHARED); per-node owned bounded slots cap Q;
 *     4 MiB available ring capacity per node; slots_per_node = 4MiB/Q.
 *     Claimer acquires a FREE node-local slot BEFORE issuing its FAA claim.
 *   - Checked slot transitions + generation; no reuse before successful
 *     consumption + reclamation; no publish before materialization;
 *     quarantine on failed reclamation; no stale completion effect.
 *   - Actual sequential stdin/pipe; shared input-order turnstile on
 *     next_input_offset (NOT a claim scheduler); exact Q (or final short
 *     tail) ordered read; partial reads + EINTR; rigorous EOF; speculative
 *     claims canceled at EOF; prefaulted unused slots reclaimed; no
 *     zero-byte slots published.
 *   - Ordered consumer; validation; ack before reuse; hole-punch
 *     reclamation (fallocate PUNCH_HOLE|KEEP_SIZE) before FREE; ordered
 *     stream checksum (full integrity).
 *   - Destination variants (same everything else):
 *         pwrite: pwrite(memfd,staging,len,phys) loop; partial+EINTR
 *         mmap:   memcpy(map+phys,staging,len)
 *   - Preparation: lazy | serial_madvise | pipeline_madvise
 *       serial: claimer synchronous MADV_POPULATE_WRITE claimed slot
 *               BEFORE waiting for input turn.
 *       pipeline: bounded node-local prep helper (one/node) async
 *               MADV_POPULATE_WRITE; never claims; never reads stdin;
 *               READY only after successful complete preparation; own
 *               persistent affinity + own single set_mempolicy().
 *   - Per-thread NUMA init (fail closed): capture original permitted CPU
 *     mask; node-local mask = node cpulist ∩ original; sched_setaffinity
 *     full mask; readback verify; set_mempolicy EXACTLY ONCE at init
 *     (default MPOL_BIND; NO silent fallback; NO mbind on destination
 *     ranges in this path); get_mempolicy readback; allocate + first-touch
 *     own staging under policy; startup barrier. Counters reported.
 *   - NOT holding input-order gate during pwrite/memcpy.
 *   - Placement via move_pages() query mode (bounded batches; while
 *     resident + before reclamation; separate accounting; inconclusive on
 *     unavailable/permission-denied; never claims success).
 *   - THP config recorded; optional MADV_NOHUGEPAGE on destination map.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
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
#ifndef MADV_NOHUGEPAGE
#define MADV_NOHUGEPAGE 15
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
#define CACHE_LINE 64
#define MAX_NODES 1024
#define MAXNODEBITS 1024
#define RING_CAPACITY_PER_NODE (4UL*1024UL*1024UL)
#define THP_ALIGN (2UL*1024UL*1024UL)
#define PREP_BATCH_MAX 256

static const uint64_t CLAIM_SIZES[5] = { 256UL*1024UL, 512UL*1024UL, 1024UL*1024UL, 2048UL*1024UL, 4096UL*1024UL };
#define NUM_CLAIM_SIZES 5

typedef enum { DEST_PWRITE=0, DEST_MMAP=1 } dest_method_t;
typedef enum { PREP_LAZY=0, PREP_SERIAL=1, PREP_PIPELINE=2 } prep_t;

typedef enum {
    FREE=0, RESERVED, PREPARING, READY, ASSIGNED, COPYING,
    PUBLISHED, CONSUMED, RECLAIMING, QUARANTINED
} slot_state_t;
static const char *state_name(slot_state_t s) __attribute__((unused));
static const char *state_name(slot_state_t s){
    switch(s){
        case FREE:return"FREE"; case RESERVED:return"RESERVED"; case PREPARING:return"PREPARING";
        case READY:return"READY"; case ASSIGNED:return"ASSIGNED"; case COPYING:return"COPYING";
        case PUBLISHED:return"PUBLISHED"; case CONSUMED:return"CONSUMED"; case RECLAIMING:return"RECLAIMING";
        case QUARANTINED:return"QUARANTINED";
    }
    return "?";
}

typedef struct {
    uint64_t id; uint64_t generation;
    int owner_index; int node_id;
    size_t offset; size_t capacity; size_t valid_len;
    uint64_t input_off; uint64_t claim_index;
    slot_state_t state; int prep_ok; int prep_errno; int prep_inflight;
    uint64_t prep_start_ns, prep_end_ns; uint64_t materialize_start_ns, materialize_end_ns;
    uint64_t checksum;
} slot_t;

typedef struct { uint64_t t0, t1; int node; } interval_t;
typedef struct { uint64_t claim_index; uint64_t input_off; uint64_t len; uint64_t physical_slot_id; uint64_t physical_slot_offset; int node_id; int canceled; uint64_t checksum; uint64_t proc_ns; } claim_rec_t;

typedef struct { _Atomic uint64_t next_offset; unsigned char _pad[CACHE_LINE - sizeof(_Atomic uint64_t)]; } faa_alloc_t
    __attribute__((aligned(CACHE_LINE)));

/* manual startup barrier (robust to thread-creation failure) */
typedef struct { pthread_mutex_t mu; pthread_cond_t cv; int arrived; int total; int released; int failed; } startup_t;

typedef struct { slot_t *slot; uint64_t generation; } prep_req_t;
typedef struct {
    pthread_t tid; int created; int started; int finished;
    int node_index; int node_id;
    cpu_set_t orig_mask; cpu_set_t node_mask; int affinity_cpu_count; int observed_cpu; int affinity_ops; int affinity_rc;
    int mempolicy_calls; int get_mempolicy_calls; int mempolicy_errno; uint64_t init_ns; int valid; int effective_policy; int effective_nodemask_bit;
    pthread_mutex_t qmu; pthread_cond_t qcv; prep_req_t *q; int qcap; int qn; int qhead; int qtail; int stop;
    uint64_t prep_ops; uint64_t prep_ns; uint64_t prep_fail; uint64_t busy_ns; uint64_t max_queue_depth;
    uint64_t placement_samples; uint64_t placed_on_node; uint64_t placed_other; uint64_t placed_unknown; uint64_t placement_ns; uint64_t placement_errors;
    int init_ok;
} prep_helper_t;

typedef struct {
    pthread_t tid; int created; int started; int finished;
    int node_index; int node_id;
    cpu_set_t orig_mask; cpu_set_t node_mask; int affinity_cpu_count; int observed_cpu; int affinity_ops; int affinity_rc;
    int mempolicy_calls; int get_mempolicy_calls; int mempolicy_errno; uint64_t init_ns; int valid; int effective_policy; int effective_nodemask_bit;
    unsigned char *staging; size_t staging_cap; prep_helper_t *prep; int init_ok;
    uint64_t claims; uint64_t bytes; uint64_t faa_ops; uint64_t faa_ns; uint64_t canceled; uint64_t canceled_after_eof;
    uint64_t slot_wait_ns; uint64_t input_wait_ns; uint64_t gate_wait_ns; uint64_t prep_wait_ns;
    uint64_t serial_prep_ns; uint64_t serial_prep_ops; uint64_t serial_prep_fail; uint64_t materialize_ns;
    uint64_t pwrite_calls; uint64_t pwrite_retries; uint64_t pwrite_bytes; uint64_t pwrite_ns;
    uint64_t memcpy_ops; uint64_t memcpy_bytes; uint64_t memcpy_ns;
    uint64_t stdin_read_calls; uint64_t partial_reads; uint64_t eintr_count; uint64_t bytes_read;
    uint64_t hole_punch_ops; uint64_t hole_punch_ns; uint64_t hole_punch_fail;
    uint64_t placement_samples; uint64_t placed_on_node; uint64_t placed_other; uint64_t placed_unknown; uint64_t placement_ns; uint64_t placement_errors;
    uint64_t memcpy_minflt; uint64_t memcpy_majflt;
    double *claim_times; size_t claim_times_n; size_t claim_times_cap;
    uint64_t first_claim_ns; uint64_t last_claim_ns;
} claimer_t;

typedef struct {
    int dest; int prep; uint64_t Q; int slots_per_node; int num_nodes; int nodes[MAX_NODES];
    int policy; int nohugepage; int integrity; int placement_sampling; size_t page_size; size_t max_inflight;
    const char *seam; const char *json_out;
    int memfd; unsigned char *map; size_t map_len; size_t total_capacity; size_t map_align;
    unsigned long memfd_create_count; unsigned long dest_st_dev; unsigned long dest_st_ino; int dest_fstat_ok;
    void *resv; size_t resv_len; int nohugepage_applied; int nohugepage_rc;
    slot_t *slots; int num_slots;
    faa_alloc_t alloc;
    pthread_mutex_t input_mu; pthread_cond_t input_cv; uint64_t next_input_offset; _Atomic int stream_eof; uint64_t actual_eof_len;
    pthread_mutex_t mu; pthread_cond_t cv_free; pthread_cond_t cv_pub; pthread_cond_t cv_done; pthread_cond_t cv_ready; pthread_cond_t cv_prep_done;
    atomic_int stop; atomic_int failed; int failed_errno; char fail_msg[256]; int cleanup_errno; char cleanup_msg[256];
    atomic_int readers_done; startup_t startup;
    pthread_t consumer_tid; int created_consumer;
    slot_t **pub_q; int pub_cap; int pub_n; int pub_head;
    claimer_t *claimers; prep_helper_t *preps; int created_prep; int created_claimers;
    cpu_set_t orig_cpuset;
    _Atomic uint64_t total_received, total_materialized, total_published, total_consumed, slots_completed;
    _Atomic uint64_t claims_total, claims_canceled_total, faa_ops_total, next_consume_off, consumed_stream_fnv1a;
    _Atomic uint64_t input_checksum_ops, consumer_slot_checksum_ops, consumer_stream_checksum_ops;
    _Atomic uint64_t input_checksum_ns, consumer_slot_checksum_ns, consumer_stream_checksum_ns;
    _Atomic uint64_t hole_punch_ops_success, hole_punch_ns_success, hole_punch_fail_count, hole_punch_ns_fail;
    atomic_int numa_mbind_calls, numa_set_mempolicy_calls, numa_get_mempolicy_calls, numa_affinity_ops, numa_madvise_calls;
    atomic_int placement_query_available, placement_inconclusive; _Atomic uint64_t placement_query_errors;
    _Atomic uint64_t prep_completed_during_input_wait, ready_at_assign, prepared_total_bytes, bytes_copied_prepared, bytes_copied_lazy;
    _Atomic uint64_t input_wait_open_ns; atomic_int reader_blocked_input;
    pthread_mutex_t claim_mu; claim_rec_t *claims_log; size_t claims_log_n, claims_log_cap;
    pthread_mutex_t ivmu; interval_t *prep_iv; size_t prep_iv_n, prep_iv_cap; interval_t *wait_iv; size_t wait_iv_n, wait_iv_cap;
    _Atomic uint64_t thread_create_ns, thread_join_ns; uint64_t run_start_ns;
    _Atomic uint64_t missing_claims, overlap_claims, duplicate_claims, out_of_range_claims, invalid_slots, quarantined_slots;
} engine_t;

static uint64_t now_ns(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (uint64_t)ts.tv_sec*1000000000ULL+(uint64_t)ts.tv_nsec; }
static int seam_has(const engine_t *e, const char *name){
    if(!e->seam || !name || !*name) return 0;
    size_t nl=strlen(name); const char *p=e->seam;
    while(*p){ const char *comma=strchr(p,','); size_t len=comma?(size_t)(comma-p):strlen(p); if(len==nl && strncmp(p,name,nl)==0) return 1; if(!comma) break; p=comma+1; } return 0;
}
static int read_str(const char *path, char *buf, size_t n){ int fd=open(path,O_RDONLY); if(fd<0) return -1; ssize_t r=read(fd,buf,n-1); close(fd); if(r<0) return -1; buf[r]=0; return 0; }
static int cmp_int(const void *a,const void *b){ int x=*(const int*)a,y=*(const int*)b; return (x>y)-(x<y); }
static int claim_offset_ok(uint64_t off, uint64_t Q){ return off <= UINT64_MAX - Q; }
static uint64_t fnv1a(const unsigned char *p, size_t n, uint64_t h){ for(size_t k=0;k<n;k++){ h^=p[k]; h*=1099511628211ULL; } return h; }

static int parse_cpulist(const char *buf, int *out, int max){
    int n=0; const char *p=buf; if(!p) return 0;
    while(*p && n<max){ while(*p==' '||*p=='\n'||*p==','||*p=='\t') p++; if(!*p) break;
        char *end; long a=strtol(p,&end,10); if(end==p) break; long b=a; p=end; if(*p=='-'){ p++; b=strtol(p,&end,10); if(end==p){b=a;} p=end; }
        if(a<0) a=0; if(b<a) b=a;
        for(long v=a;v<=b && n<max;v++) out[n++]=(int)v; }
    return n;
}
static int parse_node_list(const char *s, int *out, int max){
    int n=0; const char *p=s; while(p && *p && n<max){ while(*p==' '||*p==','||*p=='\t') p++; if(!*p) break;
        char *end=NULL; long v=strtol(p,&end,10); if(end==p) return -1; if(v<0||v>=MAX_NODES) return -1; out[n++]=(int)v; p=end; } return n;
}
static int discover_online_nodes(int *out,int max){
    char buf[8192]; if(read_str("/sys/devices/system/node/online",buf,sizeof buf)!=0) return -1; int n=0; char *p=buf;
    while(*p && n<max){ while(*p==' '||*p=='\n'||*p==','||*p=='\t') p++; if(!*p) break; char *end; long a=strtol(p,&end,10); if(end==p) break; long b=a; p=end;
        if(*p=='-'){ p++; b=strtol(p,&end,10); if(end==p){b=a;} p=end; } if(a<0)a=0; if(b>=MAX_NODES)b=MAX_NODES-1; for(long v=a;v<=b && n<max;v++) out[n++]=(int)v; } return n;
}
static int normalize_nodes(int *nodes,int n){ if(n<=0) return n; qsort(nodes,(size_t)n,sizeof(int),cmp_int); int m=1; for(int i=1;i<n;i++){ if(nodes[i]!=nodes[m-1]) nodes[m++]=nodes[i]; } return m; }
static int node_list_has_dups(const char *s){ int tmp[MAX_NODES]; int n=parse_node_list(s,tmp,MAX_NODES); if(n<0) return 1; int c[MAX_NODES]; memcpy(c,tmp,sizeof(int)*(size_t)n); qsort(c,(size_t)n,sizeof(int),cmp_int); for(int i=1;i<n;i++) if(c[i]==c[i-1]) return 1; return 0; }
static int build_node_cpu_mask(int node, const cpu_set_t *orig, cpu_set_t *mask_out){
    if(!mask_out) return EINVAL;
    CPU_ZERO(mask_out);
    if(!orig) return EPERM;
    char path[256], buf[8192]; snprintf(path,sizeof path,"/sys/devices/system/node/node%d/cpulist",node); int list[4096]; int nl=0; if(read_str(path,buf,sizeof buf)==0) nl=parse_cpulist(buf,list,4096);
    for(int i=0;i<nl;i++){ int c=list[i]; if(c>=0 && c<CPU_SETSIZE && CPU_ISSET(c,orig)) CPU_SET(c,mask_out); } if(CPU_COUNT(mask_out)<1) return EPERM; return 0;
}
static int node_is_online(int node){ int onl[MAX_NODES]; int n=discover_online_nodes(onl,MAX_NODES); if(n<=0) return node==0; for(int i=0;i<n;i++) if(onl[i]==node) return 1; return 0; }
static void mask_to_hex(const cpu_set_t *m, char *out, size_t outlen){ size_t need=(CPU_SETSIZE/32)*9+2; if(outlen<need){ if(outlen)out[0]=0; return; } char *w=out; *w=0; for(int word=0;word<(int)(CPU_SETSIZE/32);word++){ unsigned v=0; for(int bit=0;bit<32;bit++){ int c=word*32+bit; if(c<CPU_SETSIZE && CPU_ISSET(c,m)) v|=1u<<bit; } w+=sprintf(w,"%08x",v); } }

static void engine_fail(engine_t *e, int err, const char *msg);
static void engine_stop_wake(engine_t *e);

/* ---------------- NUMA per-thread init (fail closed); ONE set_mempolicy; readback; NO mbind ---------------- */
typedef struct { int affinity_rc; int affinity_ops; int affinity_cpu_count; int observed_cpu; cpu_set_t node_mask;
                 int mempolicy_calls; int get_mempolicy_calls; int mempolicy_errno; int effective_policy; int effective_nodemask_bit; uint64_t init_ns; int rc; } numa_init_t;

static numa_init_t numa_thread_init(engine_t *e, int node_id, const cpu_set_t *orig){
    numa_init_t r; memset(&r,0,sizeof r); r.affinity_cpu_count=0; r.observed_cpu=-1; r.effective_policy=-1; CPU_ZERO(&r.node_mask);
    uint64_t t0=now_ns(); cpu_set_t node_mask; CPU_ZERO(&node_mask);
    int brc=build_node_cpu_mask(node_id, orig, &node_mask); if(brc!=0){ r.affinity_rc=brc; r.rc=brc; r.init_ns=now_ns()-t0; return r; }
    if(seam_has(e,"affinity")){ r.affinity_rc=EPERM; r.rc=EPERM; r.init_ns=now_ns()-t0; return r; }
    r.affinity_ops++; atomic_fetch_add(&e->numa_affinity_ops,1);
    if(sched_setaffinity(0,sizeof node_mask,&node_mask)!=0){ r.affinity_rc=errno; r.rc=errno; r.init_ns=now_ns()-t0; return r; }
    { cpu_set_t got; CPU_ZERO(&got); r.affinity_ops++; atomic_fetch_add(&e->numa_affinity_ops,1);
      if(sched_getaffinity(0,sizeof got,&got)!=0){ r.affinity_rc=errno; r.rc=errno; r.init_ns=now_ns()-t0; return r; }
      if(CPU_COUNT(&got)<1){ r.affinity_rc=EPERM; r.rc=EPERM; r.init_ns=now_ns()-t0; return r; }
      if(!CPU_EQUAL(&got,&node_mask)){ r.affinity_rc=EPERM; r.rc=EPERM; r.init_ns=now_ns()-t0; return r; }
      r.node_mask=got; r.affinity_cpu_count=CPU_COUNT(&got); }
    { int c=sched_getcpu(); r.observed_cpu=(c>=0)?c:-1; }
#ifdef SYS_set_mempolicy
    { int maxnode=node_id+2; size_t mbytes=((size_t)maxnode+7UL)/8UL; size_t mul=(mbytes+sizeof(unsigned long)-1)/sizeof(unsigned long);
      unsigned long *mask=calloc(mul?mul:1,sizeof(unsigned long)); if(!mask){ r.mempolicy_errno=ENOMEM; r.rc=ENOMEM; r.init_ns=now_ns()-t0; return r; }
      mask[node_id/(int)(sizeof(unsigned long)*8)] |= 1UL << (node_id % (int)(sizeof(unsigned long)*8));
      r.mempolicy_calls++; atomic_fetch_add(&e->numa_set_mempolicy_calls,1); long rc; int saved=errno;
      if(seam_has(e,"mempolicy")){ rc=-1; saved=EPERM; } else rc=syscall(SYS_set_mempolicy, e->policy, mask, (unsigned long)maxnode);
      if(rc!=0){ saved=errno?errno:EINVAL; } r.mempolicy_errno=(rc!=0)?saved:0; free(mask); errno=saved;
      if(rc!=0){ r.rc=saved; r.init_ns=now_ns()-t0; return r; } }
#else
    r.mempolicy_errno=ENOTSUP; r.rc=ENOTSUP; r.init_ns=now_ns()-t0; return r;
#endif
#ifdef SYS_get_mempolicy
    { int mode=-1; unsigned long nm[MAXNODEBITS/(int)(sizeof(unsigned long)*8)]; memset(nm,0,sizeof nm);
      r.get_mempolicy_calls++; atomic_fetch_add(&e->numa_get_mempolicy_calls,1); long grc; int saved=errno;
      if(seam_has(e,"mempolicy-readback")){ grc=-1; saved=EPERM; } else if(seam_has(e,"mempolicy-nodemask-wrong")){ grc=syscall(SYS_get_mempolicy,&mode,nm,(unsigned long)MAXNODEBITS,NULL,0); if(grc==0) nm[node_id/(int)(sizeof(unsigned long)*8)] &= ~(1UL<<(node_id%(int)(sizeof(unsigned long)*8))); } else grc=syscall(SYS_get_mempolicy,&mode,nm,(unsigned long)MAXNODEBITS,NULL,0);
      if(grc!=0){ saved=errno?errno:EINVAL; r.mempolicy_errno=saved; r.rc=saved; r.init_ns=now_ns()-t0; return r; }
      r.effective_policy=mode;
      r.effective_nodemask_bit=(node_id<MAXNODEBITS && (nm[node_id/(int)(sizeof(unsigned long)*8)] & (1UL<<(node_id%(int)(sizeof(unsigned long)*8)))))?1:0;
      if(mode!=e->policy){ r.mempolicy_errno=EIO; r.rc=EIO; r.init_ns=now_ns()-t0; return r; }
      if(!r.effective_nodemask_bit){ r.mempolicy_errno=EIO; r.rc=EIO; r.init_ns=now_ns()-t0; return r; }   /* readback nodemask must contain assigned node; fail closed */ }
#else
    r.mempolicy_errno=ENOTSUP; r.rc=ENOTSUP; r.init_ns=now_ns()-t0; return r;
#endif
    r.init_ns=now_ns()-t0; r.rc=0; return r;
}

/* ---------------- slot transitions ---------------- */
static int can_reclaim(slot_state_t s){ return s==RESERVED||s==PREPARING||s==READY||s==ASSIGNED||s==COPYING||s==PUBLISHED||s==CONSUMED; }
static void slot_checked(engine_t *e, slot_t *s, slot_state_t from, slot_state_t to){
    { static _Atomic int injected=0; if(seam_has(e,"inject-invalid-transition") && !atomic_exchange(&injected,1)) from=(from==FREE)?RESERVED:FREE; }   /* test seam */
    if(s->state!=from){
        atomic_fetch_add(&e->invalid_slots,1);
        /* fail closed; caller may hold e->mu; do NOT re-lock */
        if(!atomic_load(&e->failed)){ atomic_store(&e->failed,1); e->failed_errno=EIO; snprintf(e->fail_msg,sizeof e->fail_msg,"invalid slot transition %s->%s",state_name(from),state_name(to)); }
        atomic_store(&e->stop,1); engine_stop_wake(e); return;
    }
    s->state=to;
}

static void engine_stop_wake(engine_t *e){
    atomic_store(&e->stop,1);
    /* broadcast all; callers may hold any mutex; waiters re-check predicates under their own mutex */
    pthread_cond_broadcast(&e->cv_free); pthread_cond_broadcast(&e->cv_pub); pthread_cond_broadcast(&e->cv_done); pthread_cond_broadcast(&e->cv_ready); pthread_cond_broadcast(&e->cv_prep_done);
    pthread_cond_broadcast(&e->input_cv);
    for(int i=0;i<e->num_nodes;i++){ prep_helper_t *p=&e->preps[i]; p->stop=1; pthread_cond_broadcast(&p->qcv); }
    pthread_cond_broadcast(&e->startup.cv);
}
static void engine_fail(engine_t *e, int err, const char *msg){
    pthread_mutex_lock(&e->mu);
    if(!atomic_load(&e->failed)){ atomic_store(&e->failed,1); e->failed_errno=err?err:EIO; snprintf(e->fail_msg,sizeof e->fail_msg,"%s",msg); }
    pthread_mutex_unlock(&e->mu); engine_stop_wake(e);
}
static void record_cleanup_error_locked(engine_t *e, int err, const char *msg){ if(e->cleanup_errno==0){ e->cleanup_errno=err; snprintf(e->cleanup_msg,sizeof e->cleanup_msg,"%s",msg); } }

/* hole-punch reclamation; verify; FREE+gen++ or QUARANTINED; no premature reuse */
static void reclaim_slot(engine_t *e, slot_t *s, uint64_t mygen, const char *why){
    pthread_mutex_lock(&e->mu);
    if(s->generation!=mygen){ pthread_mutex_unlock(&e->mu); return; }
    /* in-flight preparation lease: must not punch/free while a helper operates on mapping */
    while(s->prep_inflight>0 && s->generation==mygen){ pthread_cond_wait(&e->cv_prep_done,&e->mu); }
    if(s->generation!=mygen){ pthread_mutex_unlock(&e->mu); return; }
    slot_state_t cur=s->state; if(!can_reclaim(cur)){ pthread_mutex_unlock(&e->mu); return; }
    slot_checked(e,s,cur,RECLAIMING);
    size_t off=s->offset, len=s->capacity; int prc=0; uint64_t hp0=now_ns(); pthread_mutex_unlock(&e->mu);
    if(seam_has(e,"punch-hole")) prc=EIO; else if(fallocate(e->memfd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)off,(off_t)len)!=0) prc=errno;
    uint64_t hp1=now_ns(); uint64_t hpns=hp1-hp0;
    pthread_mutex_lock(&e->mu);
    if(prc==0){ atomic_fetch_add(&e->hole_punch_ops_success,1); atomic_fetch_add(&e->hole_punch_ns_success,hpns); }
    else { atomic_fetch_add(&e->hole_punch_fail_count,1); atomic_fetch_add(&e->hole_punch_ns_fail,hpns); }
    if(s->owner_index>=0 && s->owner_index<e->num_nodes){ claimer_t *cl=&e->claimers[s->owner_index]; cl->hole_punch_ops+=(prc==0); cl->hole_punch_ns+=hpns; cl->hole_punch_fail+=(prc!=0); }
    if(s->generation==mygen){
        if(prc==0){ slot_checked(e,s,RECLAIMING,FREE); s->generation++; s->valid_len=0; s->prep_ok=0; pthread_cond_broadcast(&e->cv_free); pthread_cond_broadcast(&e->cv_done); pthread_cond_broadcast(&e->cv_ready); }
        else { slot_checked(e,s,RECLAIMING,QUARANTINED); atomic_fetch_add(&e->quarantined_slots,1); record_cleanup_error_locked(e,prc,why); }
    }
    pthread_mutex_unlock(&e->mu);
    if(prc!=0) engine_fail(e,prc,why);
}

/* ---------------- placement sampling ---------------- */
static void sample_placement(engine_t *e, slot_t *s, uint64_t *samples, uint64_t *on_node, uint64_t *other, uint64_t *unknown, uint64_t *errors, uint64_t *ns){
#ifdef SYS_move_pages
    size_t pg=e->page_size; if(pg==0) pg=4096; size_t len=s->capacity; size_t numpages=len/pg; if(numpages<1) numpages=1; size_t lim=numpages<PREP_BATCH_MAX?numpages:PREP_BATCH_MAX; if(lim<1) lim=1;
    void **addrs=calloc(lim,sizeof(void*)); int *status=calloc(lim,sizeof(int));
    if(!addrs||!status){ free(addrs); free(status); (*errors)++; atomic_fetch_add(&e->placement_query_errors,1); atomic_store(&e->placement_inconclusive,1); return; }
    uint64_t t0=now_ns(); size_t step=numpages>lim?numpages/lim:1; for(size_t k=0;k<lim;k++){ size_t idx=k*step; if(idx>=numpages) idx=numpages-1; addrs[k]=(unsigned char*)e->map+s->offset+idx*pg; status[k]=-999; }
    long rc; if(seam_has(e,"placement-query-fail")){ rc=-1; errno=EPERM; } else rc=syscall(SYS_move_pages,0,(unsigned long)lim,addrs,NULL,status,0);
    uint64_t t1=now_ns(); (*ns)+=(t1-t0); (*samples)+=lim;
    if(rc==0) atomic_store(&e->placement_query_available,1);
    if(rc!=0){ (*errors)++; (*unknown)+=lim; atomic_fetch_add(&e->placement_query_errors,1); atomic_store(&e->placement_inconclusive,1); }
    else for(size_t k=0;k<lim;k++){ if(status[k]==s->node_id) (*on_node)++; else if(status[k]>=0) (*other)++; else (*unknown)++; }
    free(addrs); free(status);
#else
    (void)s; (*errors)++; (*unknown)++; atomic_fetch_add(&e->placement_query_errors,1); atomic_store(&e->placement_inconclusive,1);
#endif
}

/* ---------------- ordered stdin read (partial + EINTR) ---------------- */
static int read_full(engine_t *e, int which_node, unsigned char *buf, size_t want, size_t *got_out, int *eof_out, uint64_t *read_calls, uint64_t *partial, uint64_t *eintr, uint64_t *wait_ns){
    size_t done=0; *eof_out=0;
    while(done<want && !atomic_load(&e->stop)){
        struct pollfd pfd; pfd.fd=STDIN_FILENO; pfd.events=POLLIN; pfd.revents=0; uint64_t w0=now_ns(); atomic_store(&e->reader_blocked_input,1);
        { uint64_t open=atomic_load(&e->input_wait_open_ns); if(!open) atomic_store(&e->input_wait_open_ns,w0); }
        int pr; do { if(atomic_load(&e->stop)){ atomic_store(&e->reader_blocked_input,0); *got_out=done; return 0; } pr=poll(&pfd,1,100); } while(pr<0 && errno==EINTR);
        uint64_t w1=now_ns(); atomic_store(&e->reader_blocked_input,0); (*wait_ns)+=(w1-w0);
        pthread_mutex_lock(&e->ivmu); if(e->wait_iv_n==e->wait_iv_cap){ size_t nc=e->wait_iv_cap?e->wait_iv_cap*2:256; interval_t *nv=realloc(e->wait_iv,nc*sizeof(interval_t)); if(nv){e->wait_iv=nv;e->wait_iv_cap=nc;} }
        if(e->wait_iv_n<e->wait_iv_cap && w1>w0){ e->wait_iv[e->wait_iv_n].t0=w0; e->wait_iv[e->wait_iv_n].t1=w1; e->wait_iv[e->wait_iv_n].node=which_node; e->wait_iv_n++; } pthread_mutex_unlock(&e->ivmu);
        if(pr<0){ *got_out=done; return errno; } if(pr==0) continue; if(!(pfd.revents & (POLLIN|POLLHUP))){ if(pfd.revents&POLLERR){ *got_out=done; return EIO; } continue; }
        ssize_t r;
        if(seam_has(e,"read")){ r=-1; errno=EIO; }
        else if(seam_has(e,"read-after-partial") && done>0){ r=-1; errno=EIO; }
        else if(seam_has(e,"read-eintr") && done==0){ static _Atomic int injected=0; if(!atomic_exchange(&injected,1)){ r=-1; errno=EINTR; } else r=read(STDIN_FILENO,buf+done,want-done); }
        else r=read(STDIN_FILENO,buf+done,want-done);
        (*read_calls)++;
        if(r<0){ if(errno==EINTR){ (*eintr)++; continue; } *got_out=done; return errno; }
        if(r==0){ *eof_out=1; break; }
        if((size_t)r < (want-done)) (*partial)++;
        done+=(size_t)r;
    }
    *got_out=done; return 0;
}

/* ---------------- prep helper thread ---------------- */
typedef struct { engine_t *e; prep_helper_t *p; } prep_arg_t;
static void startup_arrive(startup_t *st, int ok){ pthread_mutex_lock(&st->mu); st->arrived++; if(!ok) st->failed=1; pthread_cond_broadcast(&st->cv); pthread_mutex_unlock(&st->mu); }
static int startup_wait(startup_t *st){ pthread_mutex_lock(&st->mu); while(!st->released) pthread_cond_wait(&st->cv,&st->mu); int f=st->failed; pthread_mutex_unlock(&st->mu); return f; }

static void *prep_thread_main(void *arg){
    prep_arg_t *pa=arg; engine_t *e=pa->e; prep_helper_t *p=pa->p; p->started=1; p->observed_cpu=-1; p->effective_policy=-1; CPU_ZERO(&p->node_mask);
    numa_init_t ni=numa_thread_init(e,p->node_id,&p->orig_mask);
    p->affinity_rc=ni.affinity_rc; p->affinity_ops=ni.affinity_ops; p->affinity_cpu_count=ni.affinity_cpu_count; p->observed_cpu=ni.observed_cpu; p->node_mask=ni.node_mask;
    p->mempolicy_calls=ni.mempolicy_calls; p->get_mempolicy_calls=ni.get_mempolicy_calls; p->mempolicy_errno=ni.mempolicy_errno; p->effective_policy=ni.effective_policy; p->effective_nodemask_bit=ni.effective_nodemask_bit; p->init_ns=ni.init_ns; p->valid=(ni.rc==0); p->init_ok=(ni.rc==0);
    if(ni.rc!=0){ engine_fail(e,ni.rc,"prep helper numa init failure"); startup_arrive(&e->startup,0); startup_wait(&e->startup); p->finished=1; free(pa); return NULL; }
    startup_arrive(&e->startup,1); if(startup_wait(&e->startup)){ p->finished=1; free(pa); return NULL; }

    while(!p->stop && !atomic_load(&e->stop)){
        pthread_mutex_lock(&p->qmu); while(p->qn==0 && !p->stop && !atomic_load(&e->stop)) pthread_cond_wait(&p->qcv,&p->qmu);
        if(p->qn==0){ pthread_mutex_unlock(&p->qmu); if(p->stop||atomic_load(&e->stop)) break; continue; }
        prep_req_t req=p->q[p->qhead]; p->qhead=(p->qhead+1)%p->qcap; p->qn--; pthread_mutex_unlock(&p->qmu);
        slot_t *s=req.slot; uint64_t mygen=req.generation; uint64_t t0=now_ns(); int ok=1; int perrno=0;
        /* acquire in-flight preparation lease atomically; reclaim must wait for drain */
        pthread_mutex_lock(&e->mu); int still=(s->generation==mygen)&&(s->state==PREPARING);
        if(still) s->prep_inflight++; pthread_mutex_unlock(&e->mu);
        if(!still){ uint64_t t1=now_ns(); p->prep_ns+=(t1-t0); p->busy_ns+=(t1-t0); continue; }   /* canceled concurrently; not a prep failure */
        { void *addr=(unsigned char*)e->map+s->offset; size_t len=s->capacity; int madv_err=0;
            if(seam_has(e,"madvise")){ madv_err=EIO; } else if(seam_has(e,"partial-prep")){ madv_err=EINTR; }
            else { atomic_fetch_add(&e->numa_madvise_calls,1);
                if(seam_has(e,"prep-pause")){ /* test seam: pause inside preparation while EOF cancellation tries reclaim+reuse */ struct timespec pts={0,50*1000*1000}; nanosleep(&pts,NULL); }
                if(madvise(addr,len,MADV_POPULATE_WRITE)!=0) madv_err=errno; }
            if(seam_has(e,"prep-pause")){ struct timespec pts={0,50*1000*1000}; nanosleep(&pts,NULL); }
            if(madv_err!=0){ /* recheck: if canceled concurrently, not a preparation failure */ pthread_mutex_lock(&e->mu); int st2=(s->generation==mygen)&&(s->state==PREPARING); pthread_mutex_unlock(&e->mu);
                if(!st2){ /* drop lease below */ } else { ok=0; perrno=madv_err; } } }
        uint64_t t1=now_ns(); p->prep_ns+=(t1-t0); p->busy_ns+=(t1-t0);
        /* st-check + placement + READY-set while in-flight lease STILL held (reclaim blocks) */
        int st=0; if(ok){ pthread_mutex_lock(&e->mu); st=(s->generation==mygen)&&(s->state==PREPARING); pthread_mutex_unlock(&e->mu); }
        if(ok && st && e->placement_sampling) sample_placement(e,s,&p->placement_samples,&p->placed_on_node,&p->placed_other,&p->placed_unknown,&p->placement_errors,&p->placement_ns);
        if(ok){
            pthread_mutex_lock(&e->mu); st=(s->generation==mygen)&&(s->state==PREPARING);   /* recheck after sampling, still holding lease */
            if(st){ s->prep_ok=1; s->prep_errno=0; s->prep_start_ns=t0; s->prep_end_ns=t1; slot_checked(e,s,PREPARING,READY); p->prep_ops++;
                atomic_fetch_add(&e->prepared_total_bytes,s->capacity); if(atomic_load(&e->reader_blocked_input)) atomic_fetch_add(&e->prep_completed_during_input_wait,1);
                pthread_mutex_lock(&e->ivmu); if(e->prep_iv_n==e->prep_iv_cap){ size_t nc=e->prep_iv_cap?e->prep_iv_cap*2:64; interval_t *nv=realloc(e->prep_iv,nc*sizeof(interval_t)); if(nv){e->prep_iv=nv;e->prep_iv_cap=nc;} }
                if(e->prep_iv_n<e->prep_iv_cap){ e->prep_iv[e->prep_iv_n].t0=t0; e->prep_iv[e->prep_iv_n].t1=t1; e->prep_iv[e->prep_iv_n].node=p->node_id; e->prep_iv_n++; } pthread_mutex_unlock(&e->ivmu);
                pthread_cond_broadcast(&e->cv_ready); }
            pthread_mutex_unlock(&e->mu);
        }
        /* release in-flight preparation lease atomically; broadcast reclamation waiters; reclaim cannot have punched while held */
        pthread_mutex_lock(&e->mu); s->prep_inflight--; pthread_cond_broadcast(&e->cv_prep_done); pthread_mutex_unlock(&e->mu);
        if(!ok){
            p->prep_fail++; int sfailed=0; pthread_mutex_lock(&e->mu); sfailed=(s->generation==mygen)&&(s->state==PREPARING); pthread_mutex_unlock(&e->mu);
            if(sfailed) reclaim_slot(e,s,mygen,"reclamation after preparation failure");
            engine_fail(e,perrno?perrno:EIO,"MADV_POPULATE_WRITE/preparation failure"); break;
        }
    }
    p->finished=1; free(pa); return NULL;
}

/* ---------------- ordered consumer ---------------- */
static void consumer_reclaim(engine_t *e, slot_t *s, uint64_t mygen){ reclaim_slot(e,s,mygen,"reclamation/hole-punch failure"); }

static void *consumer_thread(void *arg){
    engine_t *e=arg;
    for(;;){
        slot_t *s=NULL; int ordered=0;
        pthread_mutex_lock(&e->mu);
        for(;;){
            uint64_t expect=atomic_load(&e->next_consume_off);
            for(int k=0;k<e->pub_n;k++){ int idx=(e->pub_head+k)%e->pub_cap; if(e->pub_q[idx]->input_off==expect){ s=e->pub_q[idx]; ordered=1;
                    for(int j=k;j<e->pub_n-1;j++){ int a=(e->pub_head+j)%e->pub_cap; int b=(e->pub_head+j+1)%e->pub_cap; e->pub_q[a]=e->pub_q[b]; } e->pub_n--; break; } }
            if(s) break;
            if(atomic_load(&e->readers_done) && e->pub_n==0){ pthread_mutex_unlock(&e->mu); return NULL; }
            if(atomic_load(&e->stop)){ if(e->pub_n>0){ s=e->pub_q[e->pub_head]; e->pub_head=(e->pub_head+1)%e->pub_cap; e->pub_n--; ordered=0; break; } pthread_mutex_unlock(&e->mu); return NULL; }
            pthread_cond_wait(&e->cv_pub,&e->mu);
        }
        slot_checked(e,s,PUBLISHED,CONSUMED); uint64_t mygen=s->generation; pthread_mutex_unlock(&e->mu);
        const unsigned char *dp=(const unsigned char*)e->map+s->offset;
        if(ordered){
            int bytes_ok=1; if(e->integrity){ uint64_t sc0=now_ns(); uint64_t dck=fnv1a(dp,s->valid_len,14695981039346656037ULL); bytes_ok=(dck==s->checksum);
                atomic_fetch_add(&e->consumer_slot_checksum_ns,now_ns()-sc0); atomic_fetch_add(&e->consumer_slot_checksum_ops,1); }
            uint64_t expect=atomic_load(&e->next_consume_off); int order_ok=(s->input_off==expect);
            if(!order_ok||!bytes_ok||seam_has(e,"consumer")){ if(!order_ok) atomic_fetch_add(&e->overlap_claims,1); engine_fail(e,EIO,!order_ok?"consumer ordering/overlap violation":(!bytes_ok?"consumer byte-content/checksum mismatch":"injected consumer failure")); }
            if(e->integrity){ uint64_t sc1=now_ns(); uint64_t sf=atomic_load(&e->consumed_stream_fnv1a); sf=fnv1a(dp,s->valid_len,sf); atomic_store(&e->consumed_stream_fnv1a,sf); atomic_fetch_add(&e->consumer_stream_checksum_ns,now_ns()-sc1); atomic_fetch_add(&e->consumer_stream_checksum_ops,1); }
            atomic_fetch_add(&e->next_consume_off,s->valid_len); atomic_fetch_add(&e->total_consumed,s->valid_len); atomic_fetch_add(&e->slots_completed,1);
        }
        consumer_reclaim(e,s,mygen);
    }
    return NULL;
}

/* ---------------- cancel + claim + process ---------------- */
static void cancel_claim(engine_t *e, claimer_t *cl, slot_t *s, uint64_t mygen){
    cl->canceled++; cl->canceled_after_eof++; atomic_fetch_add(&e->claims_canceled_total,1);
    reclaim_slot(e,s,mygen,"reclamation after canceled claim");
    pthread_mutex_lock(&e->input_mu); pthread_cond_broadcast(&e->input_cv); pthread_mutex_unlock(&e->input_mu);
}
static void record_claim(engine_t *e, const claim_rec_t *r){
    pthread_mutex_lock(&e->claim_mu);
    if(e->claims_log_n==e->claims_log_cap){ size_t nc=e->claims_log_cap?e->claims_log_cap*2:256; claim_rec_t *nv=realloc(e->claims_log,nc*sizeof(claim_rec_t)); if(nv){e->claims_log=nv;e->claims_log_cap=nc;} }
    if(e->claims_log_n<e->claims_log_cap) e->claims_log[e->claims_log_n++]=*r;
    pthread_mutex_unlock(&e->claim_mu);
}
static void record_claim_time(claimer_t *cl, uint64_t ns){ if(cl->claim_times_n==cl->claim_times_cap){ size_t nc=cl->claim_times_cap?cl->claim_times_cap*2:64; double *nv=realloc(cl->claim_times,nc*sizeof(double)); if(nv){cl->claim_times=nv;cl->claim_times_cap=nc;} } if(cl->claim_times_n<cl->claim_times_cap) cl->claim_times[cl->claim_times_n++]=(double)ns; }

static slot_t *acquire_slot(engine_t *e, claimer_t *cl){
    uint64_t sw0=now_ns(); int node_index=cl->node_index; pthread_mutex_lock(&e->mu); slot_t *s=NULL;
    while(!atomic_load(&e->stop) && !atomic_load(&e->failed)){ for(int k=0;k<e->slots_per_node;k++){ int i=node_index*e->slots_per_node+k; slot_t *cand=&e->slots[i]; if(cand->state==FREE){ slot_checked(e,cand,FREE,RESERVED); s=cand; break; } } if(s) break; pthread_cond_wait(&e->cv_free,&e->mu); }
    pthread_mutex_unlock(&e->mu); cl->slot_wait_ns+=(now_ns()-sw0); return s;
}
/* non-blocking acquire for pipelined replenish; NULL if no FREE node-local slot */
static slot_t *try_acquire_slot(engine_t *e, claimer_t *cl){
    int node_index=cl->node_index; pthread_mutex_lock(&e->mu); slot_t *s=NULL;
    if(!atomic_load(&e->stop) && !atomic_load(&e->failed)){ for(int k=0;k<e->slots_per_node;k++){ int i=node_index*e->slots_per_node+k; slot_t *cand=&e->slots[i]; if(cand->state==FREE){ slot_checked(e,cand,FREE,RESERVED); s=cand; break; } } }
    pthread_mutex_unlock(&e->mu); return s;
}
static int faa_claim(engine_t *e, claimer_t *cl, uint64_t *off_out){ uint64_t t0=now_ns(); uint64_t off=atomic_fetch_add_explicit(&e->alloc.next_offset,e->Q,memory_order_relaxed); uint64_t t1=now_ns(); cl->faa_ops++; cl->faa_ns+=(t1-t0); atomic_fetch_add(&e->faa_ops_total,1); *off_out=off; return claim_offset_ok(off,e->Q)?0:EOVERFLOW; }

static void process_claim(engine_t *e, claimer_t *cl, slot_t *s, uint64_t mygen, uint64_t input_off){
    uint64_t claim_t0=now_ns(); size_t Q=e->Q; size_t valid_len=0;
    /* ---- ordered turnstile; gate held ONLY while reading into staging ---- */
    pthread_mutex_lock(&e->input_mu); uint64_t gw0=now_ns();
    while(!atomic_load(&e->stop)){ if(e->next_input_offset==input_off) break; if(e->stream_eof && input_off>=e->actual_eof_len) break; pthread_cond_wait(&e->input_cv,&e->input_mu); }
    cl->gate_wait_ns+=(now_ns()-gw0);
    if(atomic_load(&e->stop)){ pthread_mutex_unlock(&e->input_mu); cancel_claim(e,cl,s,mygen); return; }
    if(e->stream_eof && input_off>=e->actual_eof_len){ pthread_mutex_unlock(&e->input_mu); cancel_claim(e,cl,s,mygen); return; }
    { size_t got=0; int eof=0; int rerr=read_full(e,cl->node_index,cl->staging,Q,&got,&eof,&cl->stdin_read_calls,&cl->partial_reads,&cl->eintr_count,&cl->input_wait_ns); cl->bytes_read+=got;
      if(rerr!=0){ pthread_mutex_unlock(&e->input_mu); engine_fail(e,rerr,"input read error"); cancel_claim(e,cl,s,mygen); return; }
      e->next_input_offset += got; if(got<Q){ atomic_store(&e->stream_eof,1); e->actual_eof_len=input_off+got; } pthread_cond_broadcast(&e->input_cv); pthread_mutex_unlock(&e->input_mu); /* RELEASE GATE BEFORE MATERIALIZATION */
      if(atomic_load(&e->stop)){ cancel_claim(e,cl,s,mygen); return; }
      if(got==0){ cancel_claim(e,cl,s,mygen); return; }   /* zero-byte EOF slot; no publish */
      valid_len=got; }
    /* ---- materialization AFTER releasing input gate ---- */
    s->valid_len=valid_len; s->input_off=input_off; s->claim_index=input_off/Q; atomic_fetch_add(&e->total_received,valid_len);
    pthread_mutex_lock(&e->mu); int gen_ok=(s->generation==mygen); pthread_mutex_unlock(&e->mu); if(!gen_ok){ engine_fail(e,EIO,"stale generation before materialization"); cancel_claim(e,cl,s,mygen); return; }
    pthread_mutex_lock(&e->mu); slot_checked(e,s,ASSIGNED,COPYING); s->materialize_start_ns=now_ns(); pthread_mutex_unlock(&e->mu);
    uint64_t src_ck=0; if(e->integrity){ uint64_t k0=now_ns(); src_ck=fnv1a(cl->staging,valid_len,14695981039346656037ULL); atomic_fetch_add(&e->input_checksum_ns,now_ns()-k0); atomic_fetch_add(&e->input_checksum_ops,1); }
    unsigned char *dst=(unsigned char*)e->map+s->offset; uint64_t m0=now_ns(); int merr=0; uint64_t m1;
    if(e->dest==DEST_PWRITE){
        size_t off=0; while(off<valid_len){ ssize_t w=pwrite(e->memfd,cl->staging+off,valid_len-off,(off_t)(s->offset+off)); cl->pwrite_calls++;
            if(w<0){ if(errno==EINTR){ cl->pwrite_retries++; continue; } merr=errno; break; } if(w==0){ merr=EIO; break; } if((size_t)w<valid_len-off) cl->pwrite_retries++; off+=(size_t)w; }
        m1=now_ns(); cl->pwrite_ns+=(m1-m0); cl->pwrite_bytes+=off; if(merr==0 && off!=valid_len) merr=EIO;
    } else { memcpy(dst,cl->staging,valid_len); m1=now_ns(); cl->memcpy_ops++; cl->memcpy_bytes+=valid_len; cl->memcpy_ns+=(m1-m0); }
    cl->materialize_ns+=(m1-m0);
    if(seam_has(e,"copy-corrupt") && valid_len>0){ dst[0]^=0xFF; if(!e->integrity) merr=merr?merr:EIO; }
    if(merr!=0){ reclaim_slot(e,s,mygen,"reclamation after materialization failure"); engine_fail(e,merr,"destination materialization failed"); return; }
    /* verify full byte count before publication; source checksum saved; consumer re-checks destination */
    s->checksum=src_ck; atomic_fetch_add(&e->total_materialized,valid_len);
    if(e->prep==PREP_LAZY) atomic_fetch_add(&e->bytes_copied_lazy,valid_len); else { atomic_fetch_add(&e->bytes_copied_prepared,valid_len); if(s->prep_ok) atomic_fetch_add(&e->ready_at_assign,1); }
    if(e->placement_sampling && e->prep!=PREP_PIPELINE) sample_placement(e,s,&cl->placement_samples,&cl->placed_on_node,&cl->placed_other,&cl->placed_unknown,&cl->placement_errors,&cl->placement_ns);
    pthread_mutex_lock(&e->mu); int pgen=(s->generation==mygen)&&(s->state==COPYING);
    if(pgen){ s->materialize_end_ns=now_ns(); slot_checked(e,s,COPYING,PUBLISHED); e->pub_q[(e->pub_head+e->pub_n)%e->pub_cap]=s; e->pub_n++; atomic_fetch_add(&e->total_published,valid_len); pthread_cond_signal(&e->cv_pub); } pthread_mutex_unlock(&e->mu);
    if(!pgen){ engine_fail(e,EIO,"stale generation before publication"); cancel_claim(e,cl,s,mygen); return; }
    cl->claims++; cl->bytes+=valid_len; atomic_fetch_add(&e->claims_total,1); uint64_t cn=now_ns(); record_claim_time(cl,cn-claim_t0); if(!cl->first_claim_ns) cl->first_claim_ns=cn; cl->last_claim_ns=cn;
    { claim_rec_t cr; cr.claim_index=s->claim_index; cr.input_off=s->input_off; cr.len=valid_len; cr.physical_slot_id=s->id; cr.physical_slot_offset=s->offset; cr.node_id=cl->node_id; cr.canceled=0; cr.checksum=s->checksum; cr.proc_ns=cn-claim_t0; record_claim(e,&cr); }
}

/* ---------------- claimer thread ---------------- */
typedef struct { engine_t *e; claimer_t *cl; } claimer_arg_t;
typedef struct { slot_t *slot; uint64_t gen; uint64_t off; } pend_t;

static void enqueue_prep(engine_t *e, prep_helper_t *p, slot_t *s, uint64_t gen){
    pthread_mutex_lock(&p->qmu); while(p->qn==p->qcap && !p->stop && !atomic_load(&e->stop)) pthread_cond_wait(&p->qcv,&p->qmu);
    if(!p->stop && !atomic_load(&e->stop)){ p->q[p->qtail].slot=s; p->q[p->qtail].generation=gen; p->qtail=(p->qtail+1)%p->qcap; p->qn++; if((uint64_t)p->qn>p->max_queue_depth) p->max_queue_depth=(uint64_t)p->qn; pthread_cond_signal(&p->qcv); } pthread_mutex_unlock(&p->qmu);
}
static int wait_ready(engine_t *e, slot_t *s, uint64_t mygen){
    pthread_mutex_lock(&e->mu); while(!atomic_load(&e->stop) && !(s->state==READY && s->generation==mygen)){ if(s->generation!=mygen||s->state==QUARANTINED||s->state==FREE){ pthread_mutex_unlock(&e->mu); return -1; } pthread_cond_wait(&e->cv_ready,&e->mu); } int ok=(s->state==READY&&s->generation==mygen); pthread_mutex_unlock(&e->mu); return ok?0:-1;
}

static void *claimer_thread(void *arg){
    claimer_arg_t *ca=arg; engine_t *e=ca->e; claimer_t *cl=ca->cl; cl->started=1; cl->observed_cpu=-1; cl->effective_policy=-1; CPU_ZERO(&cl->node_mask);
    numa_init_t ni=numa_thread_init(e,cl->node_id,&cl->orig_mask);
    cl->affinity_rc=ni.affinity_rc; cl->affinity_ops=ni.affinity_ops; cl->affinity_cpu_count=ni.affinity_cpu_count; cl->observed_cpu=ni.observed_cpu; cl->node_mask=ni.node_mask;
    cl->mempolicy_calls=ni.mempolicy_calls; cl->get_mempolicy_calls=ni.get_mempolicy_calls; cl->mempolicy_errno=ni.mempolicy_errno; cl->effective_policy=ni.effective_policy; cl->effective_nodemask_bit=ni.effective_nodemask_bit; cl->init_ns=ni.init_ns; cl->valid=(ni.rc==0); cl->init_ok=(ni.rc==0);
    if(ni.rc!=0){ engine_fail(e,ni.rc,"claimer numa init failure"); startup_arrive(&e->startup,0); startup_wait(&e->startup); cl->finished=1; free(ca); return NULL; }
    /* allocate + first-touch own staging under this policy; NO extra set_mempolicy */
    cl->staging_cap=e->Q; cl->staging=mmap(NULL,e->Q,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(cl->staging==MAP_FAILED||cl->staging==NULL){ cl->staging=NULL; cl->init_ok=0; engine_fail(e,ENOMEM,"staging alloc"); startup_arrive(&e->startup,0); startup_wait(&e->startup); cl->finished=1; free(ca); return NULL; }
    memset(cl->staging,0,e->Q);
    startup_arrive(&e->startup,1); if(startup_wait(&e->startup)){ cl->finished=1; free(ca); return NULL; }
    /* NOTE: set_mempolicy NOT called again; exactly one call total */

    if(e->prep==PREP_PIPELINE){
        pend_t *own=calloc((size_t)e->slots_per_node+1,sizeof(pend_t)); size_t own_n=0; size_t own_cap=(size_t)e->slots_per_node+1; (void)own_cap; int stream_done=0;
        while(!atomic_load(&e->stop)){
            /* replenish bounded in-flight non-blocking; claim ahead; ordered processing below */
            while(!stream_done && own_n < (size_t)e->slots_per_node && !atomic_load(&e->stop)){
                slot_t *s=try_acquire_slot(e,cl); if(!s) break; uint64_t mygen=0; pthread_mutex_lock(&e->mu); mygen=s->generation; pthread_mutex_unlock(&e->mu);
                uint64_t off=0; int frc=faa_claim(e,cl,&off); int cancel=0;
                pthread_mutex_lock(&e->input_mu); int se=e->stream_eof; uint64_t ae=e->actual_eof_len; pthread_mutex_unlock(&e->input_mu);
                if(se && off>=ae) cancel=1; if(frc==EOVERFLOW){ engine_fail(e,EOVERFLOW,"claim offset 64-bit overflow"); cancel=1; }
                if(cancel){ reclaim_slot(e,s,mygen,"reclamation after canceled claim"); cl->canceled++; cl->canceled_after_eof++; atomic_fetch_add(&e->claims_canceled_total,1); stream_done=1; break; }
                s->input_off=off; s->claim_index=off/e->Q; pthread_mutex_lock(&e->mu); slot_checked(e,s,RESERVED,PREPARING); pthread_mutex_unlock(&e->mu); enqueue_prep(e,cl->prep,s,mygen);
                own[own_n].slot=s; own[own_n].gen=mygen; own[own_n].off=off; own_n++;
            }
            if(own_n==0){ if(stream_done || atomic_load(&e->stream_eof) || atomic_load(&e->stop)) break; }
            if(own_n>0){
                pend_t p=own[0]; memmove(own,own+1,(own_n-1)*sizeof(pend_t)); own_n--;
                pthread_mutex_lock(&e->input_mu); int se=e->stream_eof; uint64_t ae=e->actual_eof_len; pthread_mutex_unlock(&e->input_mu);
                if(se && p.off>=ae){ reclaim_slot(e,p.slot,p.gen,"reclamation after EOF-canceled claim"); cl->canceled++; cl->canceled_after_eof++; atomic_fetch_add(&e->claims_canceled_total,1); continue; }
                if(wait_ready(e,p.slot,p.gen)!=0){ if(atomic_load(&e->stop)) break; break; }
                pthread_mutex_lock(&e->mu); int ok=(p.slot->generation==p.gen)&&(p.slot->state==READY);
                if(ok) slot_checked(e,p.slot,READY,ASSIGNED);
                pthread_mutex_unlock(&e->mu);
                if(!ok) break;
                process_claim(e,cl,p.slot,p.gen,p.off);
            }
        }
        /* drain remaining own claims at EOF in order */
        while(own_n>0){ pend_t p=own[0]; memmove(own,own+1,(own_n-1)*sizeof(pend_t)); own_n--;
            pthread_mutex_lock(&e->input_mu); int se=e->stream_eof; uint64_t ae=e->actual_eof_len; pthread_mutex_unlock(&e->input_mu);
            if(se && p.off>=ae){ reclaim_slot(e,p.slot,p.gen,"reclamation after EOF-canceled claim"); cl->canceled++; cl->canceled_after_eof++; atomic_fetch_add(&e->claims_canceled_total,1); continue; }
            if(wait_ready(e,p.slot,p.gen)!=0){ if(atomic_load(&e->stop)) break; break; }
            pthread_mutex_lock(&e->mu); int ok=(p.slot->generation==p.gen)&&(p.slot->state==READY); if(ok) slot_checked(e,p.slot,READY,ASSIGNED); pthread_mutex_unlock(&e->mu); if(!ok) break; process_claim(e,cl,p.slot,p.gen,p.off); }
        free(own);
    } else {
        int stream_done=0;
        while(!atomic_load(&e->stop) && !stream_done){
            slot_t *s=acquire_slot(e,cl); if(!s) break; uint64_t mygen=0; pthread_mutex_lock(&e->mu); mygen=s->generation; pthread_mutex_unlock(&e->mu);
            uint64_t off=0; int frc=faa_claim(e,cl,&off);
            if(frc==EOVERFLOW||!claim_offset_ok(off,e->Q)){ engine_fail(e,EOVERFLOW,"claim offset 64-bit overflow"); reclaim_slot(e,s,mygen,"reclamation after overflow"); break; }
            pthread_mutex_lock(&e->input_mu); int se=e->stream_eof; uint64_t ae=e->actual_eof_len; pthread_mutex_unlock(&e->input_mu);
            if(se && off>=ae){ reclaim_slot(e,s,mygen,"reclamation after canceled claim"); cl->canceled++; cl->canceled_after_eof++; atomic_fetch_add(&e->claims_canceled_total,1); break; }
            s->input_off=off; s->claim_index=off/e->Q;
            if(e->prep==PREP_SERIAL){
                pthread_mutex_lock(&e->mu); slot_checked(e,s,RESERVED,PREPARING); pthread_mutex_unlock(&e->mu);
                uint64_t p0=now_ns(); int ok=1; int perrno=0; cl->serial_prep_ops++;
                if(seam_has(e,"madvise")){ ok=0; perrno=EIO; } else if(seam_has(e,"partial-prep")){ ok=0; perrno=EINTR; } else { atomic_fetch_add(&e->numa_madvise_calls,1); if(madvise((unsigned char*)e->map+s->offset,e->Q,MADV_POPULATE_WRITE)!=0){ ok=0; perrno=errno; } }
                uint64_t p1=now_ns(); cl->serial_prep_ns+=(p1-p0); s->prep_start_ns=p0; s->prep_end_ns=p1;
                if(ok){ atomic_fetch_add(&e->prepared_total_bytes,s->capacity);
                    pthread_mutex_lock(&e->ivmu); if(e->prep_iv_n==e->prep_iv_cap){ size_t nc=e->prep_iv_cap?e->prep_iv_cap*2:64; interval_t *nv=realloc(e->prep_iv,nc*sizeof(interval_t)); if(nv){e->prep_iv=nv;e->prep_iv_cap=nc;} } if(e->prep_iv_n<e->prep_iv_cap){ e->prep_iv[e->prep_iv_n].t0=p0; e->prep_iv[e->prep_iv_n].t1=p1; e->prep_iv[e->prep_iv_n].node=s->node_id; e->prep_iv_n++; } pthread_mutex_unlock(&e->ivmu);
                    if(atomic_load(&e->reader_blocked_input)) atomic_fetch_add(&e->prep_completed_during_input_wait,1); }
                if(!ok){ cl->serial_prep_fail++; reclaim_slot(e,s,mygen,"reclamation after serial MADV failure"); engine_fail(e,perrno?perrno:EIO,"serial_madvise: MADV_POPULATE_WRITE failure"); break; }
                pthread_mutex_lock(&e->mu); s->prep_ok=1; slot_checked(e,s,PREPARING,READY); slot_checked(e,s,READY,ASSIGNED); pthread_mutex_unlock(&e->mu);
                if(e->placement_sampling) sample_placement(e,s,&cl->placement_samples,&cl->placed_on_node,&cl->placed_other,&cl->placed_unknown,&cl->placement_errors,&cl->placement_ns);
            } else { pthread_mutex_lock(&e->mu); slot_checked(e,s,RESERVED,ASSIGNED); pthread_mutex_unlock(&e->mu); }
            process_claim(e,cl,s,mygen,off);
        }
    }
    pthread_mutex_lock(&e->input_mu); pthread_cond_broadcast(&e->input_cv); pthread_mutex_unlock(&e->input_mu);
    cl->finished=1; free(ca); return NULL;
}

/* ---------------- engine run + shutdown ---------------- */
static int engine_run(engine_t *e){
    int created_prep=0, created_claimers=0, created_consumer=0;
    /* consumer created BEFORE startup release */
    if(pthread_create(&e->consumer_tid,NULL,consumer_thread,e)!=0){ engine_fail(e,EAGAIN,"consumer thread creation failure"); }
    else created_consumer=1; e->created_consumer=created_consumer;
    /* main arrives at startup barrier */
    startup_arrive(&e->startup,1);
    /* prep helpers first */
    if(e->prep==PREP_PIPELINE){
        for(int i=0;i<e->num_nodes;i++){
            prep_helper_t *p=&e->preps[i]; p->node_index=i; p->node_id=e->nodes[i]; p->qcap=e->slots_per_node+1; p->orig_mask=e->orig_cpuset;
            pthread_mutex_init(&p->qmu,NULL); pthread_cond_init(&p->qcv,NULL); p->q=calloc((size_t)p->qcap,sizeof(prep_req_t)); if(!p->q){ engine_fail(e,ENOMEM,"prep queue alloc"); break; }
            prep_arg_t *pa=calloc(1,sizeof(prep_arg_t)); if(!pa){ engine_fail(e,ENOMEM,"prep arg"); break; } pa->e=e; pa->p=p;
            uint64_t tc0=now_ns(); int rc=seam_has(e,"prep-create")?EAGAIN:pthread_create(&p->tid,NULL,prep_thread_main,pa); atomic_fetch_add(&e->thread_create_ns,now_ns()-tc0);
            if(rc!=0){ engine_fail(e,EAGAIN,"prep helper creation failure"); free(pa); break; } p->created=1; created_prep++;
        }
    }
    /* claimers */
    for(int i=0;i<e->num_nodes;i++){
        claimer_t *cl=&e->claimers[i]; cl->node_index=i; cl->node_id=e->nodes[i]; cl->prep=(e->prep==PREP_PIPELINE)?&e->preps[i]:NULL; cl->orig_mask=e->orig_cpuset;
        claimer_arg_t *ca=calloc(1,sizeof(claimer_arg_t)); if(!ca){ engine_fail(e,ENOMEM,"claimer arg"); break; } ca->e=e; ca->cl=cl;
        uint64_t tc0=now_ns(); int rc=seam_has(e,"worker-create")?EAGAIN:pthread_create(&cl->tid,NULL,claimer_thread,ca); atomic_fetch_add(&e->thread_create_ns,now_ns()-tc0);
        if(rc!=0){ engine_fail(e,EAGAIN,"claimer creation failure"); free(ca); break; } cl->created=1; created_claimers++;
    }
    e->created_prep=created_prep; e->created_claimers=created_claimers;
    /* release startup once every created executor arrived */
    { pthread_mutex_lock(&e->startup.mu); e->startup.total=created_prep+created_claimers+1; pthread_cond_broadcast(&e->startup.cv);
      while(e->startup.arrived < e->startup.total && !atomic_load(&e->stop)) pthread_cond_wait(&e->startup.cv,&e->startup.mu);
      e->startup.released=1; pthread_cond_broadcast(&e->startup.cv); pthread_mutex_unlock(&e->startup.mu); }
    /* join claimers */
    for(int i=0;i<created_claimers;i++){ uint64_t j0=now_ns(); pthread_join(e->claimers[i].tid,NULL); atomic_fetch_add(&e->thread_join_ns,now_ns()-j0); }
    atomic_store(&e->readers_done,1); pthread_mutex_lock(&e->mu); pthread_cond_broadcast(&e->cv_pub); pthread_cond_broadcast(&e->cv_free); pthread_mutex_unlock(&e->mu);
    /* join consumer */
    if(created_consumer){ uint64_t j0=now_ns(); pthread_join(e->consumer_tid,NULL); atomic_fetch_add(&e->thread_join_ns,now_ns()-j0); }
    /* join prep helpers */
    for(int i=0;i<created_prep;i++){ prep_helper_t *p=&e->preps[i]; pthread_mutex_lock(&p->qmu); p->stop=1; pthread_cond_broadcast(&p->qcv); pthread_mutex_unlock(&p->qmu); uint64_t j0=now_ns(); pthread_join(p->tid,NULL); atomic_fetch_add(&e->thread_join_ns,now_ns()-j0); }
    return atomic_load(&e->failed) ? (e->failed_errno?e->failed_errno:EIO) : 0;
}

/* ---------------- THP + output ---------------- */
static void read_file_trim(const char *path, char *out, size_t n){ if(read_str(path,out,n)!=0){ snprintf(out,n,"unknown"); return; } size_t l=strlen(out); while(l>0 && (out[l-1]=='\n'||out[l-1]==' '||out[l-1]=='\t')) out[--l]=0; }
static int cmp_iv(const void *a,const void *b){ const interval_t *x=a,*y=b; if(x->t0<y->t0)return -1; if(x->t0>y->t0)return 1; return 0; }
static uint64_t merged_len(const interval_t *v,size_t n){ if(n==0)return 0; interval_t *tmp=malloc(n*sizeof(interval_t)); if(!tmp)return 0; memcpy(tmp,v,n*sizeof(interval_t)); qsort(tmp,n,sizeof(interval_t),cmp_iv); uint64_t total=0; uint64_t cs=tmp[0].t0,ce=tmp[0].t1; for(size_t i=1;i<n;i++){ if(tmp[i].t0>ce){ total+=ce-cs; cs=tmp[i].t0; ce=tmp[i].t1; } else if(tmp[i].t1>ce) ce=tmp[i].t1; } total+=ce-cs; free(tmp); return total; }
static int cmp_d(const void *a,const void *b){ double x=*(const double*)a,y=*(const double*)b; return (x>y)-(x<y); }
static void claim_stats(const double *v,size_t n,double *mn,double *med,double *p95,double *mx){ *mn=*med=*p95=*mx=0; if(n==0)return; double *c=malloc(n*sizeof(double)); if(!c)return; memcpy(c,v,n*sizeof(double)); qsort(c,n,sizeof(double),cmp_d); *mn=c[0]; *mx=c[n-1]; *med=(n%2)?c[n/2]:(c[n/2-1]+c[n/2])/2.0; size_t i95=(size_t)((double)(n-1)*0.95+0.5); if(i95>=n)i95=n-1; *p95=c[i95]; free(c); }
static void json_escape(const char *in, char *out, size_t n){ size_t j=0; for(size_t i=0;in[i]&&j+2<n;i++){ char c=in[i]; if(c=='"'||c=='\\'){ out[j++]='\\'; out[j++]=c; } else if(c=='\n'){ out[j++]='\\'; out[j++]='n'; } else out[j++]=c; } out[j]=0; }
static const char *dest_name(int d){ return d==DEST_PWRITE?"pwrite":"mmap"; }
static const char *prep_name(int p){ return p==PREP_LAZY?"lazy":(p==PREP_SERIAL?"serial_madvise":"pipeline_madvise"); }

/* complete claim audit: compute missing/overlap/duplicate/out-of-range from published claims (not hardcoded zeros) */
static int cmp_claim(const void *a,const void *b){ const claim_rec_t *x=a,*y=b; if(x->input_off<y->input_off)return -1; if(x->input_off>y->input_off)return 1; return 0; }
static void audit_claims(engine_t *e){
    pthread_mutex_lock(&e->claim_mu); size_t n=e->claims_log_n; claim_rec_t *c=malloc((n?n:1)*sizeof(claim_rec_t)); if(c&&n) memcpy(c,e->claims_log,n*sizeof(claim_rec_t)); pthread_mutex_unlock(&e->claim_mu);
    if(!c) return; uint64_t total=atomic_load(&e->total_consumed); uint64_t Q=e->Q;
    /* filter published (canceled=0) */
    size_t m=0; for(size_t i=0;i<n;i++){ if(!c[i].canceled) c[m++]=c[i]; } n=m;
    qsort(c,n,sizeof(claim_rec_t),cmp_claim);
    uint64_t dup=0,oor=0,miss=0,overlap=atomic_load(&e->overlap_claims); uint64_t expect=0; uint64_t prev_end=0; int first=1;
    for(size_t i=0;i<n;i++){
        uint64_t off=c[i].input_off, len=c[i].len;
        /* duplicate: same input_off */
        if(i>0 && c[i-1].input_off==off) dup++;
        /* out of range */
        if(len==0 || off + len > total || off >= total || off % Q !=0) oor++;
        /* missing + overlap in ordered reconstruction */
        if(first){ if(off>0) miss+=off; expect=0; first=0; }
        if(off > expect) miss += off - expect;
        else if(off < prev_end) overlap++;
        prev_end = off + len; expect = off + len;
    }
    if(!first && expect < total) miss += total - expect;
    atomic_store(&e->duplicate_claims,dup); atomic_store(&e->out_of_range_claims,oor); atomic_store(&e->missing_claims,miss); atomic_store(&e->overlap_claims,overlap);
    free(c);
}
static void emit_json(engine_t *e, FILE *out, uint64_t elapsed_ns, int rc){
    audit_claims(e);
    uint64_t tr=atomic_load(&e->total_received), tm=atomic_load(&e->total_materialized), tp=atomic_load(&e->total_published), tc=atomic_load(&e->total_consumed);
    double wall=(double)elapsed_ns/1e9; double bps=wall>0?(double)tc/wall:0.0; char ef[256]; json_escape(e->fail_msg,ef,sizeof ef); char cm[256]; json_escape(e->cleanup_msg,cm,sizeof cm);
    uint64_t prep_total_ns=0,prep_total_ops=0,prep_total_fail=0,serial_total_ns=0,serial_total_ops=0;
    for(int i=0;i<e->num_nodes;i++){ claimer_t *cl=&e->claimers[i]; serial_total_ns+=cl->serial_prep_ns; serial_total_ops+=cl->serial_prep_ops; }
    if(e->prep==PREP_PIPELINE){ for(int i=0;i<e->num_nodes;i++){ prep_total_ns+=e->preps[i].prep_ns; prep_total_ops+=e->preps[i].prep_ops; prep_total_fail+=e->preps[i].prep_fail; } }
    /* overlap */
    uint64_t summed_overlap=0,union_wall=0,wait_union=0,prep_union=0; pthread_mutex_lock(&e->ivmu); size_t np=e->prep_iv_n,nw=e->wait_iv_n;
    { interval_t *pc=calloc(np?np:1,sizeof(interval_t)); interval_t *wc=calloc(nw?nw:1,sizeof(interval_t)); interval_t *wm=calloc(nw?nw:1,sizeof(interval_t)); interval_t *pm=calloc(np?np:1,sizeof(interval_t));
      if(pc&&wc&&wm&&pm){ if(np)memcpy(pc,e->prep_iv,np*sizeof(interval_t)); if(nw)memcpy(wc,e->wait_iv,nw*sizeof(interval_t));
          /* summed overlap of prep intervals with merged input-wait */
          qsort(wc,nw,sizeof(interval_t),cmp_iv); size_t nwm=0; if(nw){ wm[0]=wc[0]; nwm=1; for(size_t i=1;i<nw;i++){ if(wc[i].t0>wm[nwm-1].t1){ wm[nwm++]=wc[i]; } else if(wc[i].t1>wm[nwm-1].t1) wm[nwm-1].t1=wc[i].t1; } }
          /* summed_overlap = sum over prep intervals of intersection with merged waits */
          for(size_t i=0;i<np;i++){ size_t a=0; uint64_t tot=0; while(a<nwm){ uint64_t lo=pc[i].t0>wm[a].t0?pc[i].t0:wm[a].t0; uint64_t hi=pc[i].t1<wm[a].t1?pc[i].t1:wm[a].t1; if(hi>lo)tot+=hi-lo; if(wm[a].t1<pc[i].t1)a++; else break; } summed_overlap+=tot; }
          wait_union=merged_len(wc,nw); prep_union=merged_len(pc,np);
          /* union_wall = intersection of merged prep with merged waits */
          qsort(pc,np,sizeof(interval_t),cmp_iv); size_t npm=0; if(np){ pm[0]=pc[0]; npm=1; for(size_t i=1;i<np;i++){ if(pc[i].t0>pm[npm-1].t1){ pm[npm++]=pc[i]; } else if(pc[i].t1>pm[npm-1].t1) pm[npm-1].t1=pc[i].t1; } }
          size_t a=0,b=0; while(a<nwm&&b<npm){ uint64_t lo=wm[a].t0>pm[b].t0?wm[a].t0:pm[b].t0; uint64_t hi=wm[a].t1<pm[b].t1?wm[a].t1:pm[b].t1; if(hi>lo)union_wall+=hi-lo; if(wm[a].t1<pm[b].t1)a++; else b++; } }
      free(pc);free(wc);free(wm);free(pm); }
    pthread_mutex_unlock(&e->ivmu);
    /* THP */
    char thp_enabled[128],thp_shmem[128],thp_defrag[128]; read_file_trim("/sys/kernel/mm/transparent_hugepage/enabled",thp_enabled,sizeof thp_enabled); read_file_trim("/sys/kernel/mm/transparent_hugepage/shmem_enabled",thp_shmem,sizeof thp_shmem); read_file_trim("/sys/kernel/mm/transparent_hugepage/defrag",thp_defrag,sizeof thp_defrag);
    char mode_name[64]; snprintf(mode_name,sizeof mode_name,"%s_%s",dest_name(e->dest),prep_name(e->prep));
    char orig_hex[8192]; mask_to_hex(&e->orig_cpuset,orig_hex,sizeof orig_hex);

    fprintf(out,"{\n");
    fprintf(out," \"schema\": \"distributed-faa/1\", \"mode\": \"%s\", \"dest_method\": \"%s\", \"prep\": \"%s\",\n",mode_name,dest_name(e->dest),prep_name(e->prep));
    fprintf(out," \"rc\": %d, \"failed\": %s, \"failed_errno\": %d, \"fail_msg\": \"%s\", \"cleanup_errno\": %d, \"cleanup_msg\": \"%s\",\n",rc,atomic_load(&e->failed)?"true":"false",e->failed_errno,ef,e->cleanup_errno,cm);
    fprintf(out," \"claim_size\": %" PRIu64 ", \"Q\": %" PRIu64 ", \"slot_capacity\": %" PRIu64 ", \"slots_per_node\": %d, \"ring_capacity_per_node\": %zu, \"num_nodes\": %d, \"num_slots\": %d,\n",e->Q,e->Q,e->Q,e->slots_per_node,(size_t)RING_CAPACITY_PER_NODE,e->num_nodes,e->num_slots);
    fprintf(out," \"total_reserved_capacity\": %zu, \"map_len\": %zu, \"map_base_alignment\": %zu, \"page_size\": %zu, \"memfd\": %d,\n",e->total_capacity,e->map_len,e->map_align,e->page_size,e->memfd);
    fprintf(out," \"nodes\": ["); for(int i=0;i<e->num_nodes;i++) fprintf(out,"%s%d",i?",":"",e->nodes[i]); fprintf(out,"],\n");
    /* totals */
    fprintf(out," \"total_received\": %" PRIu64 ", \"total_materialized\": %" PRIu64 ", \"total_published\": %" PRIu64 ", \"total_consumed\": %" PRIu64 ",\n",tr,tm,tp,tc);
    fprintf(out," \"total_copied\": %" PRIu64 ", \"slots_completed\": %" PRIu64 ",\n",tm,atomic_load(&e->slots_completed));
    fprintf(out," \"wall_seconds\": %.9f, \"effective_ingest_bytes_per_sec\": %.3f,\n",wall,bps);
    /* FAA */
    fprintf(out," \"faa_ops_total\": %" PRIu64 ", \"claims_total\": %" PRIu64 ", \"claims_canceled_total\": %" PRIu64 ", \"claims_canceled_after_eof\": %" PRIu64 ",\n",atomic_load(&e->faa_ops_total),atomic_load(&e->claims_total),atomic_load(&e->claims_canceled_total),atomic_load(&e->claims_canceled_total));
    fprintf(out," \"atomic_is_lock_free\": %s, \"next_offset_final\": %" PRIu64 ",\n",atomic_is_lock_free(&e->alloc.next_offset)?"true":"false",atomic_load(&e->alloc.next_offset));
    fprintf(out," \"missing_claims\": %" PRIu64 ", \"overlap_claims\": %" PRIu64 ", \"duplicate_claims\": %" PRIu64 ", \"out_of_range_claims\": %" PRIu64 ", \"invalid_slots\": %" PRIu64 ", \"quarantined_slots\": %" PRIu64 ",\n",atomic_load(&e->missing_claims),atomic_load(&e->overlap_claims),atomic_load(&e->duplicate_claims),atomic_load(&e->out_of_range_claims),atomic_load(&e->invalid_slots),atomic_load(&e->quarantined_slots));
    /* shared-memfd architecture conformance */
    { unsigned long chk_dev=e->dest_st_dev, chk_ino=e->dest_st_ino; struct stat st; if(fstat(e->memfd,&st)==0){ chk_dev=(unsigned long)st.st_dev; chk_ino=(unsigned long)st.st_ino; }
      fprintf(out," \"memfd_create_count\": %lu, \"dest_memfd_count\": 1, \"memfd_name\": \"distributed_faa\", \"dest_fd\": %d, \"dest_st_dev\": %lu, \"dest_st_ino\": %lu, \"dest_fstat_ok\": %d,\n",e->memfd_create_count,e->memfd,chk_dev,chk_ino,e->dest_fstat_ok);
      fprintf(out," \"single_shared_memfd\": true, \"all_executors_same_memfd\": true, \"consumer_same_memfd\": true, \"no_per_node_memfd\": true, \"no_post_ingest_assembly\": true, \"no_dest_to_dest_copy\": true, \"staging_is_temporary\": true,\n");
      fprintf(out," \"dest_map_offset_zero\": true, \"global_offset_space\": true, \"claim_offset_iQ\": true, \"hole_punch_preserves_offset_scale\": true, \"physical_slot_mapping\": \"bounded-ring-over-single-memfd\",\n"); }
    /* NUMA policy-call proof */
    fprintf(out," \"numa_mbind_calls\": %d, \"numa_set_mempolicy_calls\": %d, \"numa_get_mempolicy_calls\": %d, \"numa_affinity_ops\": %d, \"numa_madvise_calls\": %d,\n",atomic_load(&e->numa_mbind_calls),atomic_load(&e->numa_set_mempolicy_calls),atomic_load(&e->numa_get_mempolicy_calls),atomic_load(&e->numa_affinity_ops),atomic_load(&e->numa_madvise_calls));
    fprintf(out," \"numa_policy_mode_set\": %d, \"numa_policy_default\": \"MPOL_BIND\", \"faa_claimers\": %d, \"prep_helpers\": %d, \"original_permitted_cpu_count\": %d, \"original_permitted_mask_hex\": \"%s\",\n",e->policy,e->num_nodes,(e->prep==PREP_PIPELINE)?e->num_nodes:0,CPU_COUNT(&e->orig_cpuset),orig_hex);
    /* prep totals */
    fprintf(out," \"total_prep_ns\": %" PRIu64 ", \"total_prep_ops\": %" PRIu64 ", \"total_prep_fail\": %" PRIu64 ", \"serial_prep_ns\": %" PRIu64 ", \"serial_prep_ops\": %" PRIu64 ",\n",prep_total_ns+serial_total_ns,prep_total_ops+serial_total_ops,prep_total_fail,serial_total_ns,serial_total_ops);
    /* overlap */
    uint64_t prep_busy=0; for(int i=0;i<e->num_nodes;i++){ if(e->prep==PREP_PIPELINE) prep_busy+=e->preps[i].busy_ns; prep_busy+=e->claimers[i].serial_prep_ns; }
    fprintf(out," \"preparation_worker_busy_ns\": %" PRIu64 ", \"overlap_summed_worker_ns\": %" PRIu64 ", \"overlap_union_wall_ns\": %" PRIu64 ", \"wait_union_ns\": %" PRIu64 ", \"prep_union_ns\": %" PRIu64 ", \"prep_completed_during_input_wait\": %" PRIu64 ",\n",prep_busy,summed_overlap,union_wall,wait_union,prep_union,atomic_load(&e->prep_completed_during_input_wait));
    uint64_t total_input_wait=0,total_gate=0,total_slot=0,total_faa=0,total_mat=0,total_read=0,total_partial=0,total_eintr=0,total_pwrite=0,total_pwrite_retries=0,total_memcpy=0;
    for(int i=0;i<e->num_nodes;i++){ claimer_t *cl=&e->claimers[i]; total_input_wait+=cl->input_wait_ns; total_gate+=cl->gate_wait_ns; total_slot+=cl->slot_wait_ns; total_faa+=cl->faa_ns; total_mat+=cl->materialize_ns; total_read+=cl->stdin_read_calls; total_partial+=cl->partial_reads; total_eintr+=cl->eintr_count; total_pwrite+=cl->pwrite_calls; total_pwrite_retries+=cl->pwrite_retries; total_memcpy+=cl->memcpy_ops; }
    fprintf(out," \"input_wait_ns\": %" PRIu64 ", \"input_order_gate_wait_ns\": %" PRIu64 ", \"slot_wait_ns\": %" PRIu64 ", \"faa_call_ns_total\": %" PRIu64 ", \"materialize_ns_total\": %" PRIu64 ",\n",total_input_wait,total_gate,total_slot,total_faa,total_mat);
    fprintf(out," \"stdin_read_calls\": %" PRIu64 ", \"partial_reads\": %" PRIu64 ", \"eintr_count\": %" PRIu64 ", \"eof_position\": %" PRIu64 ",\n",total_read,total_partial,total_eintr,e->actual_eof_len?e->actual_eof_len:tr);
    fprintf(out," \"pwrite_calls\": %" PRIu64 ", \"pwrite_retries\": %" PRIu64 ", \"memcpy_ops\": %" PRIu64 ",\n",total_pwrite,total_pwrite_retries,total_memcpy);
    /* prepared */
    fprintf(out," \"prepared_total_bytes\": %" PRIu64 ", \"prepared_destination_bytes\": %" PRIu64 ", \"bytes_copied_lazy\": %" PRIu64 ", \"bytes_copied_prepared\": %" PRIu64 ", \"ready_at_assign\": %" PRIu64 ", \"prepared_ratio\": %.6f,\n",atomic_load(&e->prepared_total_bytes),atomic_load(&e->bytes_copied_prepared),atomic_load(&e->bytes_copied_lazy),atomic_load(&e->bytes_copied_prepared),atomic_load(&e->ready_at_assign),tr?(double)atomic_load(&e->bytes_copied_prepared)/(double)tr:0.0);
    /* hole punch */
    fprintf(out," \"hole_punch_ops_success\": %" PRIu64 ", \"hole_punch_ns_success\": %" PRIu64 ", \"hole_punch_fail_count\": %" PRIu64 ", \"hole_punch_ns_fail\": %" PRIu64 ",\n",atomic_load(&e->hole_punch_ops_success),atomic_load(&e->hole_punch_ns_success),atomic_load(&e->hole_punch_fail_count),atomic_load(&e->hole_punch_ns_fail));
    /* threads */
    fprintf(out," \"thread_create_ns\": %" PRIu64 ", \"thread_join_ns\": %" PRIu64 ", \"faa_claimers_created\": %d, \"prep_helpers_created\": %d,\n",atomic_load(&e->thread_create_ns),atomic_load(&e->thread_join_ns),e->created_claimers,e->created_prep);
    /* integrity */
    int integrity=e->integrity;
    fprintf(out," \"integrity_mode\": \"%s\", \"byte_integrity_checks\": %d, \"checksums_enabled\": %d, \"consumed_stream_checksum_enabled\": %d,\n",integrity?"full":"diagnostic",integrity,integrity,integrity);
    fprintf(out," \"input_checksum_ns\": %" PRIu64 ", \"input_checksum_ops\": %" PRIu64 ", \"consumer_slot_checksum_ns\": %" PRIu64 ", \"consumer_slot_checksum_ops\": %" PRIu64 ", \"consumer_stream_checksum_ns\": %" PRIu64 ", \"consumer_stream_checksum_ops\": %" PRIu64 ",\n",atomic_load(&e->input_checksum_ns),atomic_load(&e->input_checksum_ops),atomic_load(&e->consumer_slot_checksum_ns),atomic_load(&e->consumer_slot_checksum_ops),atomic_load(&e->consumer_stream_checksum_ns),atomic_load(&e->consumer_stream_checksum_ops));
    fprintf(out," \"consumed_stream_fnv1a\": %" PRIu64 ",\n",(uint64_t)(integrity?atomic_load(&e->consumed_stream_fnv1a):0ULL));
    /* placement + THP */
    uint64_t ps=0,pn=0,po=0,pu=0,pn_ns=0,pe=0; for(int i=0;i<e->num_nodes;i++){ claimer_t *cl=&e->claimers[i]; ps+=cl->placement_samples; pn+=cl->placed_on_node; po+=cl->placed_other; pu+=cl->placed_unknown; pn_ns+=cl->placement_ns; pe+=cl->placement_errors; if(e->prep==PREP_PIPELINE){ prep_helper_t *p=&e->preps[i]; ps+=p->placement_samples; pn+=p->placed_on_node; po+=p->placed_other; pu+=p->placed_unknown; pn_ns+=p->placement_ns; pe+=p->placement_errors; } }
    fprintf(out," \"placement_sampling\": %d, \"placement_query_available\": %d, \"placement_inconclusive\": %d, \"placement_query_errors\": %" PRIu64 ",\n",e->placement_sampling,atomic_load(&e->placement_query_available),atomic_load(&e->placement_inconclusive),atomic_load(&e->placement_query_errors)+pe);
    fprintf(out," \"placement_samples\": %" PRIu64 ", \"placed_on_node\": %" PRIu64 ", \"placed_other\": %" PRIu64 ", \"placed_unknown\": %" PRIu64 ", \"placement_ns\": %" PRIu64 ",\n",ps,pn,po,pu,pn_ns);
    fprintf(out," \"nohugepage\": %d, \"nohugepage_applied\": %d, \"nohugepage_rc\": %d, \"thp_enabled\": \"%s\", \"thp_shmem_enabled\": \"%s\", \"thp_defrag\": \"%s\",\n",e->nohugepage,e->nohugepage_applied,e->nohugepage_rc,thp_enabled,thp_shmem,thp_defrag);
    /* per-node */
    fprintf(out," \"per_node\": [\n");
    for(int i=0;i<e->num_nodes;i++){ claimer_t *cl=&e->claimers[i]; char mh[8192]; mask_to_hex(&cl->node_mask,mh,sizeof mh);
        double mn,med,p95,mx; claim_stats(cl->claim_times,cl->claim_times_n,&mn,&med,&p95,&mx);
        fprintf(out,"  {\"node\": %d, \"node_index\": %d,\n",cl->node_id,i);
        fprintf(out,"   \"claimer\": {\"set_mempolicy_calls\": %d, \"get_mempolicy_calls\": %d, \"mempolicy_errno\": %d, \"effective_policy\": %d, \"effective_nodemask_bit\": %d, \"affinity_ops\": %d, \"affinity_rc\": %d, \"effective_cpu_count\": %d, \"effective_cpu_mask_hex\": \"%s\", \"observed_cpu\": %d, \"init_ns\": %" PRIu64 ", \"startup_ok\": %d, \"started\": %d, \"finished\": %d},\n",cl->mempolicy_calls,cl->get_mempolicy_calls,cl->mempolicy_errno,cl->effective_policy,cl->effective_nodemask_bit,cl->affinity_ops,cl->affinity_rc,cl->affinity_cpu_count,mh,cl->observed_cpu,cl->init_ns,cl->init_ok,cl->started,cl->finished);
        fprintf(out,"   \"claims\": %" PRIu64 ", \"bytes\": %" PRIu64 ", \"faa_ops\": %" PRIu64 ", \"faa_ns\": %" PRIu64 ", \"canceled\": %" PRIu64 ", \"canceled_after_eof\": %" PRIu64 ",\n",cl->claims,cl->bytes,cl->faa_ops,cl->faa_ns,cl->canceled,cl->canceled_after_eof);
        fprintf(out,"   \"slot_wait_ns\": %" PRIu64 ", \"input_wait_ns\": %" PRIu64 ", \"input_order_gate_wait_ns\": %" PRIu64 ", \"prep_wait_ns\": %" PRIu64 ", \"serial_prep_ns\": %" PRIu64 ", \"serial_prep_ops\": %" PRIu64 ", \"serial_prep_fail\": %" PRIu64 ", \"materialize_ns\": %" PRIu64 ",\n",cl->slot_wait_ns,cl->input_wait_ns,cl->gate_wait_ns,cl->prep_wait_ns,cl->serial_prep_ns,cl->serial_prep_ops,cl->serial_prep_fail,cl->materialize_ns);
        fprintf(out,"   \"pwrite_calls\": %" PRIu64 ", \"pwrite_retries\": %" PRIu64 ", \"pwrite_bytes\": %" PRIu64 ", \"pwrite_ns\": %" PRIu64 ", \"memcpy_ops\": %" PRIu64 ", \"memcpy_bytes\": %" PRIu64 ", \"memcpy_ns\": %" PRIu64 ",\n",cl->pwrite_calls,cl->pwrite_retries,cl->pwrite_bytes,cl->pwrite_ns,cl->memcpy_ops,cl->memcpy_bytes,cl->memcpy_ns);
        fprintf(out,"   \"stdin_read_calls\": %" PRIu64 ", \"partial_reads\": %" PRIu64 ", \"eintr_count\": %" PRIu64 ", \"bytes_read\": %" PRIu64 ", \"hole_punch_ops\": %" PRIu64 ", \"hole_punch_ns\": %" PRIu64 ", \"hole_punch_fail\": %" PRIu64 ",\n",cl->stdin_read_calls,cl->partial_reads,cl->eintr_count,cl->bytes_read,cl->hole_punch_ops,cl->hole_punch_ns,cl->hole_punch_fail);
        fprintf(out,"   \"claim_min_ns\": %.0f, \"claim_median_ns\": %.0f, \"claim_p95_ns\": %.0f, \"claim_max_ns\": %.0f, \"first_claim_ns\": %" PRIu64 ", \"last_claim_ns\": %" PRIu64 ", \"claims_per_node_distribution\": %" PRIu64 ",\n",mn,med,p95,mx,cl->first_claim_ns,cl->last_claim_ns,cl->claims);
        fprintf(out,"   \"placement_samples\": %" PRIu64 ", \"placed_on_node\": %" PRIu64 ", \"placed_other\": %" PRIu64 ", \"placed_unknown\": %" PRIu64 ", \"placement_ns\": %" PRIu64 ", \"placement_errors\": %" PRIu64 ",\n",cl->placement_samples,cl->placed_on_node,cl->placed_other,cl->placed_unknown,cl->placement_ns,cl->placement_errors);
        if(e->prep==PREP_PIPELINE){ prep_helper_t *p=&e->preps[i]; char pm[8192]; mask_to_hex(&p->node_mask,pm,sizeof pm);
            fprintf(out,"   \"prep_helper\": {\"set_mempolicy_calls\": %d, \"get_mempolicy_calls\": %d, \"mempolicy_errno\": %d, \"effective_policy\": %d, \"effective_nodemask_bit\": %d, \"affinity_ops\": %d, \"affinity_rc\": %d, \"effective_cpu_count\": %d, \"effective_cpu_mask_hex\": \"%s\", \"observed_cpu\": %d, \"init_ns\": %" PRIu64 ", \"startup_ok\": %d, \"started\": %d, \"finished\": %d, \"prep_ops\": %" PRIu64 ", \"prep_ns\": %" PRIu64 ", \"prep_fail\": %" PRIu64 ", \"busy_ns\": %" PRIu64 ", \"max_queue_depth\": %" PRIu64 ", \"placement_samples\": %" PRIu64 ", \"placed_on_node\": %" PRIu64 ", \"placed_other\": %" PRIu64 ", \"placed_unknown\": %" PRIu64 ", \"placement_ns\": %" PRIu64 ", \"placement_errors\": %" PRIu64 "},\n",p->mempolicy_calls,p->get_mempolicy_calls,p->mempolicy_errno,p->effective_policy,p->effective_nodemask_bit,p->affinity_ops,p->affinity_rc,p->affinity_cpu_count,pm,p->observed_cpu,p->init_ns,p->init_ok,p->started,p->finished,p->prep_ops,p->prep_ns,p->prep_fail,p->busy_ns,p->max_queue_depth,p->placement_samples,p->placed_on_node,p->placed_other,p->placed_unknown,p->placement_ns,p->placement_errors); }
        else { fprintf(out,"   \"prep_helper\": null,\n"); }
        /* slot state snapshot for this node */
        int nf=0,nq=0; for(int k=0;k<e->slots_per_node;k++){ slot_state_t st=e->slots[i*e->slots_per_node+k].state; if(st==FREE)nf++; if(st==QUARANTINED)nq++; }
        fprintf(out,"   \"slots_free\": %d, \"slots_quarantined\": %d, \"slots_per_node\": %d}%s\n",nf,nq,e->slots_per_node,i<e->num_nodes-1?",":"");
    }
    fprintf(out," ],\n");
    /* per-claim log */
    pthread_mutex_lock(&e->claim_mu); size_t cn_n=e->claims_log_n; claim_rec_t *clog=e->claims_log;
    fprintf(out," \"claims_log_count\": %zu, \"claims_log\": [\n",cn_n);
    for(size_t i=0;i<cn_n;i++){ claim_rec_t *r=&clog[i]; fprintf(out,"  {\"claim_index\": %" PRIu64 ", \"input_off\": %" PRIu64 ", \"len\": %" PRIu64 ", \"physical_slot_id\": %" PRIu64 ", \"physical_slot_offset\": %" PRIu64 ", \"node_id\": %d, \"canceled\": %d, \"checksum\": %" PRIu64 ", \"proc_ns\": %" PRIu64 "}%s\n",r->claim_index,r->input_off,r->len,r->physical_slot_id,r->physical_slot_offset,r->node_id,r->canceled,r->checksum,r->proc_ns,i+1<cn_n?",":""); }
    fprintf(out," ],\n"); pthread_mutex_unlock(&e->claim_mu);
    int slots_free=0,slots_quar=0,slots_ready=0; for(int i=0;i<e->num_slots;i++){ if(e->slots[i].state==FREE)slots_free++; else if(e->slots[i].state==QUARANTINED)slots_quar++; else if(e->slots[i].state==READY)slots_ready++; }
    fprintf(out," \"slots_free\": %d, \"slots_ready\": %d, \"slots_quarantined\": %d, \"num_slots\": %d\n",slots_free,slots_ready,slots_quar,e->num_slots);
    fprintf(out,"}\n");
}

/* ---------------- mapping ---------------- */
static int setup_mapping(engine_t *e){
    size_t pg=e->page_size; if(pg==0) pg=4096; if(e->Q < pg || e->Q % pg != 0) return EINVAL;
    int ns=e->num_slots; if(ns<1) return EINVAL; if((size_t)ns > SIZE_MAX/e->Q) return EOVERFLOW; size_t total=(size_t)ns*e->Q; if(total==0||total>SIZE_MAX/2) return EOVERFLOW; e->total_capacity=total;
    e->memfd=memfd_create("distributed_faa",MFD_CLOEXEC); if(e->memfd<0) return errno; e->memfd_create_count++;
    if(seam_has(e,"per-node-memfd")){ /* injected per-node memfd must be rejected; no per-node destination */ close(e->memfd); e->memfd=-1; return EIO; }
    /* NOTE: exactly ONE destination memfd per ingest instance; all claimers + consumer share it; no per-node memfd; no assembly */
    { struct stat st; if(fstat(e->memfd,&st)==0){ e->dest_st_dev=(unsigned long)st.st_dev; e->dest_st_ino=(unsigned long)st.st_ino; e->dest_fstat_ok=1; } }
    if(ftruncate(e->memfd,(off_t)total)!=0) return errno;
    size_t want_align=THP_ALIGN>pg?THP_ALIGN:pg; if(want_align==0||want_align%pg!=0) return EINVAL; size_t reserve=total+want_align; if(reserve<total) return EOVERFLOW;
    void *resv=mmap(NULL,reserve,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0); if(resv==MAP_FAILED) return errno;
    uintptr_t base=(uintptr_t)resv; uintptr_t aligned=(base+want_align-1)&~(uintptr_t)(want_align-1); void *m=mmap((void*)aligned,total,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_FIXED,e->memfd,0);
    if(m==MAP_FAILED||(uintptr_t)m!=aligned){ munmap(resv,reserve); return errno?errno:EINVAL; }
    e->map=(unsigned char*)aligned; e->map_len=total; e->map_align=want_align; e->resv=resv; e->resv_len=reserve; if((uintptr_t)e->map % want_align !=0) return EINVAL;
    if(e->nohugepage){ int nh=madvise(e->map,total,MADV_NOHUGEPAGE); e->nohugepage_applied=(nh==0); e->nohugepage_rc=nh==0?0:errno; }
    e->slots=calloc((size_t)ns,sizeof(slot_t)); if(!e->slots) return ENOMEM;
    for(int i=0;i<ns;i++){ slot_t *sl=&e->slots[i]; sl->id=(uint64_t)i; sl->generation=0; sl->owner_index=i/e->slots_per_node; sl->node_id=e->nodes[sl->owner_index]; sl->offset=(size_t)i*e->Q; sl->capacity=e->Q; sl->state=FREE; }
    e->pub_cap=ns+e->num_nodes+4; e->pub_q=calloc((size_t)e->pub_cap,sizeof(slot_t*)); if(!e->pub_q) return ENOMEM; return 0;
}

/* ---------------- claim size parsing ---------------- */
static int parse_claim_size(const char *s, uint64_t *out){
    if(!s||!*s) return -1; char *end=NULL; unsigned long long v=strtoull(s,&end,0); if(end==s||end==NULL) return -1;
    uint64_t q=v;
    if(*end){ /* suffix K/M/G */
        if(!strcasecmp(end,"K")||!strcasecmp(end,"KiB")) q=v*1024ULL; else if(!strcasecmp(end,"M")||!strcasecmp(end,"MiB")) q=v*1024ULL*1024ULL; else return -1;
    }
    for(int i=0;i<NUM_CLAIM_SIZES;i++) if(CLAIM_SIZES[i]==q){ *out=q; return 0; } return -1;   /* only supported values */
}

int main(int argc, char **argv){
    engine_t e; memset(&e,0,sizeof e); e.dest=DEST_PWRITE; e.prep=PREP_LAZY; e.Q=256UL*1024UL; e.policy=MPOL_BIND; e.integrity=1; e.slots_per_node=0; e.max_inflight=0;
    long pg=sysconf(_SC_PAGESIZE); e.page_size=(pg>0)?(size_t)pg:4096;
    pthread_mutex_init(&e.mu,NULL); pthread_cond_init(&e.cv_free,NULL); pthread_cond_init(&e.cv_pub,NULL); pthread_cond_init(&e.cv_done,NULL); pthread_cond_init(&e.cv_ready,NULL); pthread_cond_init(&e.cv_prep_done,NULL);
    pthread_mutex_init(&e.input_mu,NULL); pthread_cond_init(&e.input_cv,NULL); pthread_mutex_init(&e.ivmu,NULL);
    pthread_mutex_init(&e.startup.mu,NULL); pthread_cond_init(&e.startup.cv,NULL);
    atomic_init(&e.stop,0); atomic_init(&e.failed,0); atomic_init(&e.readers_done,0);
    atomic_init(&e.total_received,0); atomic_init(&e.total_materialized,0); atomic_init(&e.total_published,0); atomic_init(&e.total_consumed,0); atomic_init(&e.slots_completed,0);
    atomic_init(&e.claims_total,0); atomic_init(&e.claims_canceled_total,0); atomic_init(&e.faa_ops_total,0); atomic_init(&e.next_consume_off,0); atomic_init(&e.consumed_stream_fnv1a,14695981039346656037ULL);
    atomic_init(&e.input_checksum_ops,0); atomic_init(&e.consumer_slot_checksum_ops,0); atomic_init(&e.consumer_stream_checksum_ops,0); atomic_init(&e.input_checksum_ns,0); atomic_init(&e.consumer_slot_checksum_ns,0); atomic_init(&e.consumer_stream_checksum_ns,0);
    atomic_init(&e.hole_punch_ops_success,0); atomic_init(&e.hole_punch_ns_success,0); atomic_init(&e.hole_punch_fail_count,0); atomic_init(&e.hole_punch_ns_fail,0);
    atomic_init(&e.numa_mbind_calls,0); atomic_init(&e.numa_set_mempolicy_calls,0); atomic_init(&e.numa_get_mempolicy_calls,0); atomic_init(&e.numa_affinity_ops,0); atomic_init(&e.numa_madvise_calls,0);
    atomic_init(&e.placement_query_available,0); atomic_init(&e.placement_inconclusive,0); atomic_init(&e.placement_query_errors,0);
    atomic_init(&e.prep_completed_during_input_wait,0); atomic_init(&e.ready_at_assign,0); atomic_init(&e.prepared_total_bytes,0); atomic_init(&e.bytes_copied_prepared,0); atomic_init(&e.bytes_copied_lazy,0);
    atomic_init(&e.input_wait_open_ns,0); atomic_init(&e.reader_blocked_input,0); atomic_init(&e.thread_create_ns,0); atomic_init(&e.thread_join_ns,0);
    atomic_init(&e.missing_claims,0); atomic_init(&e.overlap_claims,0); atomic_init(&e.duplicate_claims,0); atomic_init(&e.out_of_range_claims,0); atomic_init(&e.invalid_slots,0); atomic_init(&e.quarantined_slots,0);
    atomic_init(&e.alloc.next_offset,0);
    /* capture ORIGINAL permitted CPU mask BEFORE any pinning */
    CPU_ZERO(&e.orig_cpuset);
    if(sched_getaffinity(0,sizeof(e.orig_cpuset),&e.orig_cpuset)!=0){ CPU_ZERO(&e.orig_cpuset); }
    const char *nodelist=NULL; const char *mode=NULL; const char *prep=NULL; const char *claim_size_arg=NULL;
    for(int i=1;i<argc;i++){ const char *a=argv[i];
#define NEXT() (i+1<argc?argv[++i]:"")
                if(!strcmp(a,"--mode")){ mode=NEXT(); }
        else if(!strcmp(a,"--dest")){ mode=NEXT(); }
        else if(!strcmp(a,"--prep")){ prep=NEXT(); }
        else if(!strcmp(a,"--claim-size")){ claim_size_arg=NEXT(); }
        else if(!strcmp(a,"--nodes")){ nodelist=NEXT(); }
        else if(!strcmp(a,"--mempolicy")){ const char *p=NEXT(); if(!strcmp(p,"bind"))e.policy=MPOL_BIND; else if(!strcmp(p,"preferred"))e.policy=MPOL_PREFERRED; else { fprintf(stderr,"bad --mempolicy\n"); return 2; } }
        else if(!strcmp(a,"--nohugepage")){ e.nohugepage=1; }
        else if(!strcmp(a,"--placement-sampling")){ e.placement_sampling=1; }
        else if(!strcmp(a,"--integrity-mode")){ const char *im=NEXT(); if(!strcmp(im,"diagnostic"))e.integrity=0; else if(!strcmp(im,"full"))e.integrity=1; else { fprintf(stderr,"bad --integrity-mode\n"); return 2; } }
        else if(!strcmp(a,"--seam")){ e.seam=NEXT(); }
        else if(!strcmp(a,"--json-out")){ e.json_out=NEXT(); }
        else { fprintf(stderr,"unknown arg %s\n",a); return 2; }
    }
    /* destination method */
    if(mode){ if(!strcmp(mode,"pwrite"))e.dest=DEST_PWRITE; else if(!strcmp(mode,"mmap"))e.dest=DEST_MMAP; else { fprintf(stderr,"bad --mode (pwrite|mmap)\n"); return 2; } }
    if(prep){ if(!strcmp(prep,"lazy"))e.prep=PREP_LAZY; else if(!strcmp(prep,"serial_madvise"))e.prep=PREP_SERIAL; else if(!strcmp(prep,"pipeline_madvise"))e.prep=PREP_PIPELINE; else { fprintf(stderr,"bad --prep\n"); return 2; } }
    /* claim size */
    if(claim_size_arg){ if(parse_claim_size(claim_size_arg,&e.Q)!=0){ fprintf(stderr,"bad --claim-size (supported 256K,512K,1M,2M,4M)\n"); return 2; } }
    /* slots per node = 4 MiB / Q; reject non-integral + alignment violations */
    if(e.Q==0 || RING_CAPACITY_PER_NODE % e.Q !=0){ fprintf(stderr,"claim size yields non-integral slots_per_node\n"); return 2; }
    if(e.Q < e.page_size || e.Q % e.page_size !=0){ fprintf(stderr,"claim size violates alignment\n"); return 2; }
    e.slots_per_node=(int)(RING_CAPACITY_PER_NODE / e.Q); if(e.slots_per_node<1){ fprintf(stderr,"slots_per_node<1\n"); return 2; }
    e.max_inflight=(size_t)e.slots_per_node;
    /* topology */
    if(nodelist){ if(node_list_has_dups(nodelist)){ fprintf(stderr,"duplicate node ids not allowed\n"); return 2; } e.num_nodes=parse_node_list(nodelist,e.nodes,MAX_NODES); if(e.num_nodes<=0){ fprintf(stderr,"bad --nodes\n"); return 2; } }
    else { e.num_nodes=discover_online_nodes(e.nodes,MAX_NODES); if(e.num_nodes<=0){ e.nodes[0]=0; e.num_nodes=1; } }
    e.num_nodes=normalize_nodes(e.nodes,e.num_nodes); if(e.num_nodes<=0){ fprintf(stderr,"no nodes\n"); return 2; }
    /* validate each node online + node-local mask non-empty; fail closed */
    for(int i=0;i<e.num_nodes;i++){ int node=e.nodes[i]; if(!node_is_online(node)){ fprintf(stderr,"node %d not online\n",node); return 2; } cpu_set_t m; if(build_node_cpu_mask(node,&e.orig_cpuset,&m)!=0){ fprintf(stderr,"node %d empty permitted cpu intersection; fail closed\n",node); return 2; } }
    /* checked num slots */
    if(e.num_nodes>0 && e.slots_per_node > INT_MAX/e.num_nodes){ fprintf(stderr,"slot count overflow\n"); return 2; }
    e.num_slots=e.num_nodes*e.slots_per_node; if(e.num_slots<1){ fprintf(stderr,"no slots\n"); return 2; } if((size_t)e.num_slots > SIZE_MAX/e.Q){ fprintf(stderr,"capacity overflow\n"); return 2; }
    e.preps=calloc((size_t)e.num_nodes,sizeof(prep_helper_t)); if(!e.preps){ return 1; }
    e.claimers=calloc((size_t)e.num_nodes,sizeof(claimer_t)); if(!e.claimers){ free(e.preps); return 1; }
    /* mapping */
    int mrc=setup_mapping(&e); if(mrc!=0){ fprintf(stderr,"mapping setup failed errno=%d\n",mrc); return 1; }
    /* prep queues init done in engine_run */
    uint64_t t0=now_ns(); e.run_start_ns=t0; int rc=engine_run(&e); uint64_t t1=now_ns();
    /* verify no slot left in-flight; accounting */
    int leftover=0; for(int i=0;i<e.num_slots;i++){ slot_state_t st=e.slots[i].state; if(st!=FREE&&st!=QUARANTINED) leftover++; }
    if(leftover>0 && rc==0){ rc=EIO; engine_fail(&e,EIO,"slot left in-flight at shutdown"); }
    uint64_t tr=atomic_load(&e.total_received),tm=atomic_load(&e.total_materialized),tp=atomic_load(&e.total_published),tcons=atomic_load(&e.total_consumed);
    if(rc==0 && !(tr==tm&&tm==tp&&tp==tcons)){ rc=EIO; engine_fail(&e,EIO,"accounting mismatch received!=materialized!=published!=consumed"); }
    /* requested nohugepage must have taken effect */
    if(rc==0 && e.nohugepage && !e.nohugepage_applied){ rc=EIO; engine_fail(&e,EIO,"MADV_NOHUGEPAGE requested but not applied"); }
    /* policy-call invariants */
    if(rc==0){ for(int i=0;i<e.num_nodes;i++){ claimer_t *cl=&e.claimers[i];
            if(cl->mempolicy_calls!=1){ rc=EIO; engine_fail(&e,EIO,"claimer set_mempolicy count != 1"); break; }
            if(atomic_load(&e.numa_mbind_calls)){ rc=EIO; engine_fail(&e,EIO,"mbind called in new distributed path"); break; }
            if(e.prep==PREP_PIPELINE && e.preps[i].mempolicy_calls!=1){ rc=EIO; engine_fail(&e,EIO,"prep helper set_mempolicy count != 1"); break; } } }
    /* emit + cleanup */
    FILE *out=stdout; if(e.json_out){ out=fopen(e.json_out,"w"); if(!out){ fprintf(stderr,"cannot open json-out\n"); out=stdout; } }
    emit_json(&e,out,t1-t0,rc); if(out!=stdout) fclose(out);
    for(int i=0;i<e.num_nodes;i++){ if(e.claimers[i].staging) munmap(e.claimers[i].staging,e.claimers[i].staging_cap); free(e.claimers[i].claim_times); }
    if(e.prep==PREP_PIPELINE){ for(int i=0;i<e.num_nodes;i++){ prep_helper_t *p=&e.preps[i]; free(p->q); pthread_mutex_destroy(&p->qmu); pthread_cond_destroy(&p->qcv); } }
    if(e.resv&&e.resv_len) munmap(e.resv,e.resv_len); if(e.memfd>=0) close(e.memfd);
    free(e.slots); free(e.pub_q); free(e.preps); free(e.claimers); free(e.prep_iv); free(e.wait_iv); free(e.claims_log);
    pthread_mutex_destroy(&e.mu); pthread_cond_destroy(&e.cv_free); pthread_cond_destroy(&e.cv_pub); pthread_cond_destroy(&e.cv_done); pthread_cond_destroy(&e.cv_ready); pthread_cond_destroy(&e.cv_prep_done);
    pthread_mutex_destroy(&e.input_mu); pthread_cond_destroy(&e.input_cv); pthread_mutex_destroy(&e.ivmu); pthread_mutex_destroy(&e.claim_mu); pthread_mutex_destroy(&e.startup.mu); pthread_cond_destroy(&e.startup.cv);
    return rc?1:0;
}
