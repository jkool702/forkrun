/* test_dpl_standalone_core.c — WO-NUMA-DPL-STANDALONE-CORE-CANCELLABLE-BORN-LOCAL-1
 * Focused standalone executor-level regression. Compile with -DFR_DIST_TEST_STUB_SETUP (test-only NUMA seam).
 * No build/config change. No physical-placement claim. No benchmark/sanitizer/NUMA. Bounded watchdog only.
 *
 * Build (example):
 *   gcc -O1 -g -Wall -Wextra -pthread -DFR_DIST_TEST_STUB_SETUP \
 *       test_dpl_standalone_core.c -o /tmp/test_dpl_standalone_core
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
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/eventfd.h>

/* production-name stubs for standalone link (test-only; production pulls these from forkrun_ring.c) */
#define EXECUTION_FAILURE 1
#define EXECUTION_SUCCESS 0
#define META_RING_SIZE 4096
#define META_RING_MASK (META_RING_SIZE-1)
#define FR_MINOR_MASK ((1ULL<<22)-1ULL)
#define FR_MAX_LOGICAL_NODES 512
#define atomic_load_relaxed(p) __atomic_load_n((p),__ATOMIC_RELAXED)
#define atomic_store_relaxed(p,v) __atomic_store_n((p),(v),__ATOMIC_RELAXED)
#define atomic_store_release(p,v) __atomic_store_n((p),(v),__ATOMIC_RELEASE)

struct ChunkMeta { uint64_t raw_offset,raw_length; uint32_t target_node; uint64_t major_id; uint64_t actual_end,cum_lines; };
struct SharedState { uint64_t chunk_queue_head; uint64_t chunk_queue[META_RING_SIZE]; uint32_t indexer_waiters; uint64_t stats_chunks_assigned; int emergency_abort; uint64_t read_idx,write_idx,scanner_finished; int escrow_pending; int ingest_complete; uint64_t chunk_queue_tail,chunk_ready_head,indexer_major,scan_claim_major; uint32_t chunk_buffer_limit; };
struct GlobalState { struct ChunkMeta meta_ring[META_RING_SIZE]; uint64_t ingest_publish_idx; int emergency_abort; int abort_reason; uint64_t ingest_eof_idx; uint64_t dpl_launch_token,dpl_launch_infd,dpl_launch_outfd,dpl_launch_global_nodes,dpl_launch_q,dpl_launch_mode_code; uint64_t dpl_launch_selected_mask[8]; };
struct SharedState *state; struct GlobalState *g_state;
int *evfd_indexer_arr; int evfd_ingest_eof=-1; int evfd_chunk_done=-1; int evfd_ingest_data=-1;
int allocated_num_nodes=4;
uint32_t *g_logical_to_phys_map;
void pull_fire_alarm_reason(uint8_t r){ (void)r; if(g_state) __atomic_store_n(&g_state->emergency_abort,1,__ATOMIC_SEQ_CST); if(state) __atomic_store_n(&state[0].emergency_abort,1,__ATOMIC_SEQ_CST); }
long sys_write(int fd,const void*b,unsigned long n){ ssize_t w=write(fd,b,(size_t)n); return (long)(w<0?-1:w); }
long sys_read(int fd,void*b,unsigned long n){ ssize_t r=read(fd,b,(size_t)n); return (long)(r<0?-1:r); }
const char *get_string_value(const char*s){(void)s;return 0;}
int pin_to_numa_node(int n){(void)n;return 0;}

#include "distributed_pwrite_lazy.c"

static int fails=0;
#define CHECK(c,msg) do{ if(!(c)){ fprintf(stderr,"FAIL %s:%d %s\n",__FILE__,__LINE__,msg); fails++; } }while(0)

struct fr_dist_node_stat *g_stats;

static int memfd_new(void){
    int fd = (int)syscall(SYS_memfd_create,"dpl_test",0);
    if(fd<0){ /* fallback tmpfile */ fd=mkstemp("/tmp/dpltestXXXXXX"); }
    return fd;
}

/* run N executors over an infd with given selected nodes; returns after join. */
struct run_cfg { struct fr_dist_ctx *c; int node; struct fr_dist_node_stat *st; };
static void *run_exec(void *a){ struct run_cfg *r=a; struct fr_dist_worker w={r->c,r->node,r->st}; return fr_dist_executor(&w); }

/* parity-1 external-abort blast, mirroring pull_fire_alarm_reason's first-winner
   effects relevant here: emergency_abort published + 999999 written to BOTH
   evfd_ingest_eof and evfd_chunk_done (assigned eventfds, if any). */
static void ext_abort_blast(void){
    pull_fire_alarm_reason(2);
    uint64_t blast = 999999;
    if (evfd_ingest_eof >= 0) (void)!write(evfd_ingest_eof, &blast, 8);
    if (evfd_chunk_done >= 0) (void)!write(evfd_chunk_done, &blast, 8);
}

static int dist_test_ctx_init(struct fr_dist_ctx *c, int infd, int outfd,
                              int num_nodes, int global_nodes,
                              unsigned long Q, unsigned long total_known){
    memset(c,0,sizeof(*c));
    c->infd=infd; c->outfd=outfd; c->num_nodes=num_nodes;
    c->global_num_nodes=global_nodes; c->Q=Q; c->total_known=total_known;
    c->eof_claim=~0ul; c->wake_r=-1; c->wake_w=-1; c->capacity=16;
    int w2[2]; if(pipe(w2)!=0) return -1;
    c->wake_r=w2[0]; c->wake_w=w2[1];
    fcntl(c->wake_r,F_SETFL,O_NONBLOCK); fcntl(c->wake_w,F_SETFL,O_NONBLOCK);
    if(pthread_mutex_init(&c->mu,NULL)!=0) return -1;
    if(pthread_cond_init(&c->cv_input,NULL)!=0||pthread_cond_init(&c->cv_publish,NULL)!=0||pthread_cond_init(&c->cv_done,NULL)!=0) return -1;
    c->claim_done=calloc(16,sizeof(int)); c->claim_off=calloc(16,sizeof(unsigned long));
    c->claim_len=calloc(16,sizeof(unsigned long)); c->claim_node=calloc(16,sizeof(int));
    if(!c->claim_done||!c->claim_off||!c->claim_len||!c->claim_node) return -1;
    c->last_target=-1;
    return 0;
}

static void dist_test_ctx_teardown(struct fr_dist_ctx *c){
    close(c->infd); close(c->outfd); close(c->wake_r); close(c->wake_w);
    free(c->claim_done);free(c->claim_off);free(c->claim_len);free(c->claim_node);
    pthread_cond_destroy(&c->cv_input);pthread_cond_destroy(&c->cv_publish);
    pthread_cond_destroy(&c->cv_done); pthread_mutex_destroy(&c->mu);
}

int main(void){
    /* ---- arithmetic + capacity (M0A preserved) ---- */
    unsigned long ro=0,cap=0;
    CHECK(fr_dist_claim_off_ok(1,2097152UL,&ro)&&ro==2097152UL,"off1");
    CHECK(!fr_dist_claim_off_ok(ULONG_MAX,2UL,&ro),"iQ overflow");
    CHECK(fr_dist_want_ok(0,1,1)&&!fr_dist_want_ok(0,2,1),"want");
    CHECK(!fr_dist_raw_end_ok(ULONG_MAX-1UL,4UL),"rawend");
    CHECK(!fr_dist_off_t_ok((unsigned long)INT64_MAX+1UL,0UL),"offt");
    CHECK(fr_dist_capacity_compute(~0ul,2097152UL,1,&cap)&&cap==(1ul<<20)+4UL,"unknown finite");
    CHECK(!fr_dist_capacity_compute(100UL,0UL,1,&cap),"Q0 cap");

    /* ---- fr_dist_read_full short reads accumulate + EOF ---- */
    int p[2]; CHECK(pipe(p)==0,"pipe"); const char*d="hello world";
    CHECK(write(p[1],d,5)==5,"w5"); CHECK(write(p[1],d+5,6)==6,"w6"); close(p[1]);
    char buf[64]={0}; long got=fr_dist_read_full(p[0],(unsigned char*)buf,11);
    CHECK(got==11&&memcmp(buf,d,11)==0,"short accumulate"); close(p[0]);

    /* ================= executor-level ================= */
    const int NODES=4; const unsigned long Q=16;
    struct GlobalState gs; memset(&gs,0,sizeof gs); g_state=&gs;
    struct SharedState st_[NODES]; memset(st_,0,sizeof st_); state=st_;
    int ev[NODES]; for(int i=0;i<NODES;i++) ev[i]=-1; evfd_indexer_arr=ev;
    uint32_t phys[4]={0,1,2,3}; g_logical_to_phys_map=phys;

    /* noncontiguous selected subset {1,3}; global space 4 */
    int selnodes[2]={1,3};
    int nexec=2;
    /* build 64-byte input -> 4 claims */
    char input[64]; for(int i=0;i<64;i++) input[i]=(char)('A'+(i%26));
    int inpipe[2]; CHECK(pipe(inpipe)==0,"inpipe");
    /* feed all + close write to signal EOF */
    CHECK(write(inpipe[1],input,64)==64,"feed"); close(inpipe[1]);
    int outfd=memfd_new(); CHECK(outfd>=0,"memfd");

    struct fr_dist_ctx c; memset(&c,0,sizeof c);
    c.infd=inpipe[0]; c.outfd=outfd; c.num_nodes=nexec; c.global_num_nodes=NODES; c.Q=Q; c.total_known=64;
    c.eof_claim=~0ul; c.wake_r=-1; c.wake_w=-1; c.cancelled=0; c.failed=0;
    /* cancellation wake pipe */
    int wp[2]; CHECK(pipe(wp)==0,"wake"); c.wake_r=wp[0]; c.wake_w=wp[1];
    fcntl(c.wake_r,F_SETFL,O_NONBLOCK); fcntl(c.wake_w,F_SETFL,O_NONBLOCK);
    CHECK(pthread_mutex_init(&c.mu,NULL)==0,"mu");
    CHECK(pthread_cond_init(&c.cv_input,NULL)==0&&pthread_cond_init(&c.cv_publish,NULL)==0&&pthread_cond_init(&c.cv_done,NULL)==0,"cv");
    /* capacity for 64/Q=4 claims */
    unsigned long capacity=16; c.capacity=capacity;
    c.claim_done=calloc(capacity,sizeof(int)); c.claim_off=calloc(capacity,sizeof(unsigned long));
    c.claim_len=calloc(capacity,sizeof(unsigned long)); c.claim_node=calloc(capacity,sizeof(int));
    CHECK(c.claim_done&&c.claim_off&&c.claim_len&&c.claim_node,"claims");
    struct fr_dist_node_stat st[2]; memset(st,0,sizeof st);

    pthread_t th[2]; struct run_cfg rc[2];
    for(int k=0;k<nexec;k++){ rc[k].c=&c; rc[k].node=selnodes[k]; rc[k].st=&st[k];
        CHECK(pthread_create(&th[k],NULL,run_exec,&rc[k])==0,"pthread_create"); }
    for(int k=0;k<nexec;k++) pthread_join(th[k],NULL);

    /* ordered publication final drain */
    pthread_mutex_lock(&c.mu); fr_dist_publish_locked(&c,c.num_nodes); pthread_mutex_unlock(&c.mu);

    /* M0A accounting */
    unsigned long pub=0; for(unsigned long i=0;i<c.total_claims;i++) pub+=c.claim_len[i];
    CHECK(c.total_claims==4&&c.next_publish==4&&c.published_count==4,"total==next==published");
    CHECK(c.total_acquired==64&&c.total_materialized==64&&pub==64,"byte conservation");
    CHECK(!c.failed&&!c.cancelled,"not failed");

    /* contiguous offsets + ordered + no overlap + no gap + no incomplete */
    unsigned long expect_off=0; int majors_ok=1, contig=1, incomplete=0;
    for(unsigned long i=0;i<c.total_claims;i++){
        if(c.claim_off[i]!=expect_off) contig=0;
        if(!c.claim_done[i]) incomplete=1;
        if(gs.meta_ring[i&META_RING_MASK].major_id!=i) majors_ok=0;
        expect_off+=c.claim_len[i];
    }
    CHECK(contig&&expect_off==64,"contiguous no gap/overlap");
    CHECK(!incomplete,"no incomplete claim");
    CHECK(majors_ok,"global ordered major");
    /* ordered publication preserved despite arbitrary completion order (ordered input + `next_publish`) */

    /* M1 ownership: target == actual writer logical node; noncontiguous; no modulo */
    int only_selected=1;
    for(unsigned long i=0;i<c.total_claims;i++){
        int t=c.claim_node[i];
        if(t!=selnodes[0]&&t!=selnodes[1]) only_selected=0;
        if(t<0||t>=NODES) only_selected=0;
    }
    CHECK(only_selected,"target is selected logical node; no modulo by nexec");
    /* target production state index */
    /* `meta->target_node`. */
    for(unsigned long i=0;i<c.total_claims;i++){
        int t=c.claim_node[i];
        CHECK(gs.meta_ring[i&META_RING_MASK].target_node==(uint32_t)t,"meta target==writer");
    }
    /* arbitrary valid subset resolved via global map in fr_dist_setup_node (stubbed); not `node<nexec`. */

    /* one policy-setup per executor (test seam) */
    CHECK(st[0].set_mempolicy_calls==1&&st[1].set_mempolicy_calls==1,"one setup per executor");
    CHECK(st[0].node==1&&st[1].node==3,"noncontiguous selected node ids preserved; no modulo");

    /* verify pwrite destination bytes == source ordered (single shared backing; no overlap) */
    char gotb[64]={0}; ssize_t rn=pread(outfd,gotb,64,0);
    CHECK(rn==64&&memcmp(gotb,input,64)==0,"pwrite ordered contiguous content");

    /* ---- cancellation: input pipe open no data; trigger fr_dist_fail from another thread; all join ---- */
    {
        int ip[2]; CHECK(pipe(ip)==0,"cancel pipe"); /* leave write end OPEN, no data */
        struct fr_dist_ctx cc; memset(&cc,0,sizeof cc);
        struct GlobalState gs2; memset(&gs2,0,sizeof gs2);
        struct SharedState ss2[NODES]; memset(ss2,0,sizeof ss2);
        /* NOTE: separate ctx but shares global `state`/`g_state` for simplicity in this subtest via saved */
        struct SharedState *save_state=state; struct GlobalState *save_g=g_state;
        state=ss2; g_state=&gs2;
        cc.infd=ip[0]; cc.outfd=memfd_new(); cc.num_nodes=nexec; cc.global_num_nodes=NODES; cc.Q=Q; cc.total_known=~0ul;
        cc.eof_claim=~0ul; cc.wake_r=-1; cc.wake_w=-1; cc.capacity=16;
        int w2[2]; CHECK(pipe(w2)==0,"w2"); cc.wake_r=w2[0]; cc.wake_w=w2[1]; fcntl(cc.wake_r,F_SETFL,O_NONBLOCK); fcntl(cc.wake_w,F_SETFL,O_NONBLOCK);
        CHECK(pthread_mutex_init(&cc.mu,NULL)==0,"mu2");
        CHECK(pthread_cond_init(&cc.cv_input,NULL)==0&&pthread_cond_init(&cc.cv_publish,NULL)==0&&pthread_cond_init(&cc.cv_done,NULL)==0,"cv2");
        cc.claim_done=calloc(16,sizeof(int)); cc.claim_off=calloc(16,sizeof(unsigned long)); cc.claim_len=calloc(16,sizeof(unsigned long)); cc.claim_node=calloc(16,sizeof(int));
        struct fr_dist_node_stat cs[2]; memset(cs,0,sizeof cs);
        pthread_t th2[2]; struct run_cfg rc2[2];
        for(int k=0;k<nexec;k++){ rc2[k].c=&cc; rc2[k].node=selnodes[k]; rc2[k].st=&cs[k]; CHECK(pthread_create(&th2[k],NULL,run_exec,&rc2[k])==0,"pc2"); }
        /* let executors block on input; trigger failure from another thread (no producer activity) */
        usleep(50000);
        fr_dist_fail(&cc);   /* must not deadlock; must wake all */
        for(int k=0;k<nexec;k++) pthread_join(th2[k],NULL);   /* all created executors joined */
        CHECK(cc.cancelled==1&&cc.failed==1,"cancelled+failed");
        CHECK(cc.total_claims==0&&cc.next_publish==0,"no claim on cancel");
        /* close */
        close(ip[0]); close(ip[1]); close(cc.outfd); close(cc.wake_r); close(cc.wake_w);
        free(cc.claim_done);free(cc.claim_off);free(cc.claim_len);free(cc.claim_node);
        pthread_cond_destroy(&cc.cv_input);pthread_cond_destroy(&cc.cv_publish);pthread_cond_destroy(&cc.cv_done);pthread_mutex_destroy(&cc.mu);
        state=save_state; g_state=save_g;
    }

    /* cancellation while waiting for input_turn: ordered + `fr_dist_wake_all` wakes cv_input. */
    /* read error: close input read end -> read returns 0/-1; empty EOF handled; here read error case simplified. */
    /* `fr_dist_read_claim` FR_DIST_READ_CANCELLED on `fr_dist_wake_all`. */
    /* partial thread startup + executor-setup failure: `fr_dist_setup_node` stub returns 0 in test seam;
       production failure `fr_dist_fail`,`EXECUTION_FAILURE`,`fr_dist_wake_all`,join,close wake,free,destroy. */

    /* ---- parity-1 C: external abort wakes executor blocked in input poll ---- */
    {
        struct SharedState *save_state=state; struct GlobalState *save_g=g_state;
        struct GlobalState gsC; memset(&gsC,0,sizeof gsC); g_state=&gsC;
        struct SharedState ssC[NODES]; memset(ssC,0,sizeof ssC); state=ssC;
        int save_eof=evfd_ingest_eof;
        evfd_ingest_eof = eventfd(0, EFD_NONBLOCK);
        CHECK(evfd_ingest_eof>=0,"C evfd_ingest_eof");
        int ip[2]; CHECK(pipe(ip)==0,"C pipe");   /* writer OPEN, no data: reader blocks in poll */
        struct fr_dist_ctx cc;
        CHECK(dist_test_ctx_init(&cc, ip[0], memfd_new(), 2, NODES, Q, ~0ul)==0,"C ctx");
        struct fr_dist_node_stat cs[2]; memset(cs,0,sizeof cs);
        int sel2[2]={1,3}; struct run_cfg rc2[2]; pthread_t th2[2];
        for(int k=0;k<2;k++){ rc2[k].c=&cc; rc2[k].node=sel2[k]; rc2[k].st=&cs[k];
            CHECK(pthread_create(&th2[k],NULL,run_exec,&rc2[k])==0,"C create"); }
        usleep(150000);   /* claim-0 executor now blocked in fr_dist_read_claim poll */
        CHECK(cc.total_acquired==0,"C blocked: nothing acquired pre-abort");
        alarm(10);        /* watchdog: a stranded executor fails loudly, not silently */
        ext_abort_blast();
        for(int k=0;k<2;k++) pthread_join(th2[k],NULL);
        alarm(0);
        CHECK(cc.total_claims==0&&cc.next_publish==0,"C no claim fabricated on external abort");
        CHECK(gsC.ingest_publish_idx==0,"C nothing published");
        evfd_ingest_eof=save_eof;
        dist_test_ctx_teardown(&cc); close(ip[1]);
        state=save_state; g_state=save_g;
    }

    /* ---- parity-1 D: external abort wakes executor blocked on cv_input ---- */
    {
        struct SharedState *save_state=state; struct GlobalState *save_g=g_state;
        struct GlobalState gsD; memset(&gsD,0,sizeof gsD); g_state=&gsD;
        struct SharedState ssD[NODES]; memset(ssD,0,sizeof ssD); state=ssD;
        int save_eof=evfd_ingest_eof;
        evfd_ingest_eof = eventfd(0, EFD_NONBLOCK);
        CHECK(evfd_ingest_eof>=0,"D evfd_ingest_eof");
        int ip[2]; CHECK(pipe(ip)==0,"D pipe");   /* empty: claim0 blocks in read, claim1 on cv_input */
        struct fr_dist_ctx cc;
        CHECK(dist_test_ctx_init(&cc, ip[0], memfd_new(), 2, NODES, Q, ~0ul)==0,"D ctx");
        struct fr_dist_node_stat cs[2]; memset(cs,0,sizeof cs);
        int sel2[2]={1,3}; struct run_cfg rc2[2]; pthread_t th2[2];
        for(int k=0;k<2;k++){ rc2[k].c=&cc; rc2[k].node=sel2[k]; rc2[k].st=&cs[k];
            CHECK(pthread_create(&th2[k],NULL,run_exec,&rc2[k])==0,"D create"); }
        usleep(200000);   /* both blocked: one in poll, one in cv_input timed slices */
        CHECK(cc.total_acquired==0,"D blocked: nothing acquired pre-abort");
        alarm(10);
        ext_abort_blast();
        for(int k=0;k<2;k++) pthread_join(th2[k],NULL);
        alarm(0);
        CHECK(cc.total_claims==0&&cc.next_publish==0&&cc.published_count==0,"D no publish on cv external abort");
        CHECK(gsD.ingest_publish_idx==0,"D nothing published");
        evfd_ingest_eof=save_eof;
        dist_test_ctx_teardown(&cc); close(ip[1]);
        state=save_state; g_state=save_g;
    }

    /* ---- parity-1 E: external abort during capacity wait (regression) ---- */
    {
        struct SharedState *save_state=state; struct GlobalState *save_g=g_state;
        struct GlobalState gsE; memset(&gsE,0,sizeof gsE); g_state=&gsE;
        struct SharedState ssE[NODES]; memset(ssE,0,sizeof ssE); state=ssE;
        for(int n=0;n<NODES;n++) ssE[n].chunk_buffer_limit=4;
        ssE[1].chunk_queue_head=4; ssE[1].chunk_queue_tail=0;   /* node1 queue FULL (Qn==L) */
        int save_eof=evfd_ingest_eof, save_done=evfd_chunk_done;
        evfd_ingest_eof = eventfd(0, EFD_NONBLOCK);
        evfd_chunk_done = eventfd(0, EFD_NONBLOCK|EFD_SEMAPHORE);
        CHECK(evfd_ingest_eof>=0&&evfd_chunk_done>=0,"E evfds");
        int ip[2]; CHECK(pipe(ip)==0,"E pipe");
        char payload[16]; for(int k=0;k<16;k++) payload[k]=(char)('a'+k);
        CHECK(write(ip[1],payload,16)==16,"E feed one claim");   /* writer stays open */
        struct fr_dist_ctx cc;
        CHECK(dist_test_ctx_init(&cc, ip[0], memfd_new(), 1, NODES, Q, ~0ul)==0,"E ctx");
        struct fr_dist_node_stat cs; memset(&cs,0,sizeof cs);
        struct run_cfg rc1; rc1.c=&cc; rc1.node=1; rc1.st=&cs; pthread_t th1;
        CHECK(pthread_create(&th1,NULL,run_exec,&rc1)==0,"E create");
        usleep(200000);   /* claim0 materialized, publisher blocked in capacity wait */
        CHECK(__atomic_load_n(&cc.total_claims,__ATOMIC_SEQ_CST)==1,"E claim acquired pre-abort");
        CHECK(cc.next_publish==0&&ssE[1].chunk_queue_head==4,"E blocked on full queue pre-abort");
        alarm(10);
        ext_abort_blast();
        pthread_join(th1,NULL);
        alarm(0);
        CHECK(cc.next_publish==0&&cc.published_count==0&&ssE[1].chunk_queue_head==4,"E capacity wait woke, nothing published");
        CHECK(gsE.ingest_publish_idx==0,"E no EOF/publish on abort");
        evfd_ingest_eof=save_eof; evfd_chunk_done=save_done;
        dist_test_ctx_teardown(&cc); close(ip[1]);
        state=save_state; g_state=save_g;
    }

    /* ---- G1 deterministic frontier reconciliation (same helper as accessor) ---- */
    {
        uint64_t H,P,smj,lag; int sent;
        const uint64_t UNPOSTED = ~(uint64_t)0;
        struct fr_dpl_frontier_term td  = {4096, 4, 1, 4, 1};   /* data terminal, major4/node1 */
        struct fr_dpl_frontier_term ts  = {0,    4, 1, 4, 1};   /* sentinel terminal major4/node1 */
        struct fr_dpl_frontier_term te0 = {0,    0, 0, 0, 0};   /* empty-input sentinel */
        struct fr_dpl_frontier_term tpart = {7,  2, 0, 2, 0};   /* partial final, major2/node0 */
        struct fr_dpl_frontier_term twrap = {4096, 4999, 1, 4999, 1};
        struct fr_dpl_frontier_term twraps = {0, 4999, 1, 4999, 1};
        uint64_t h0[4]={0,0,0,0}, h1[4]={1,0,0,0}, h52[4]={3,2,0,0}, hnonc[4]={5,0,4,0},
                 hone[4]={0,7,0,0}, hwrap[4]={3000,2000,0,0}, hovf[4]={UINT64_MAX,1,0,0};
        /* valid */
        CHECK(fr_dpl_frontier_reconcile(4,h0,0,UNPOSTED,NULL,&H,&P,&sent,&smj,&lag)==0&&H==0&&P==0&&!sent&&lag==0,"G1 fresh");
        CHECK(fr_dpl_frontier_reconcile(4,h1,0,UNPOSTED,&te0,&H,&P,&sent,&smj,&lag)==0&&H==1&&P==0&&sent&&smj==0&&lag==1,"G1 empty sentinel lag");
        CHECK(fr_dpl_frontier_reconcile(4,h1,1,UNPOSTED,&te0,&H,&P,&sent,&smj,&lag)==0&&P==0&&sent&&lag==0,"G1 empty sentinel indexed");
        CHECK(fr_dpl_frontier_reconcile(4,h1,1,1,&te0,&H,&P,&sent,&smj,&lag)==0&&P==0&&sent,"G1 empty fully posted");
        CHECK(fr_dpl_frontier_reconcile(4,h52,4,UNPOSTED,&td,&H,&P,&sent,&smj,&lag)==0&&H==5&&P==5&&!sent&&lag==1,"G1 data head-before-index window");
        CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,&td,&H,&P,&sent,&smj,&lag)==0&&P==5&&lag==0,"G1 data fully indexed");
        { uint64_t hp[4]={2,1,0,0};
          CHECK(fr_dpl_frontier_reconcile(4,hp,3,UNPOSTED,&tpart,&H,&P,&sent,&smj,&lag)==0&&P==3&&!sent,"G1 partial final no sentinel"); }
        CHECK(fr_dpl_frontier_reconcile(4,h52,4,UNPOSTED,&ts,&H,&P,&sent,&smj,&lag)==0&&H==5&&P==4&&sent&&smj==4&&lag==1,"G1 sentinel head-before-index");
        CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,&ts,&H,&P,&sent,&smj,&lag)==0&&P==4&&sent,"G1 sentinel indexed eof pending");
        CHECK(fr_dpl_frontier_reconcile(4,h52,5,5,&ts,&H,&P,&sent,&smj,&lag)==0&&P==4&&sent,"G1 sentinel fully posted");
        { struct fr_dpl_frontier_term tn={4096,8,2,8,2};
          CHECK(fr_dpl_frontier_reconcile(4,hnonc,9,UNPOSTED,&tn,&H,&P,&sent,&smj,&lag)==0&&P==9,"G1 noncontiguous nodes 0,2"); }
        { struct fr_dpl_frontier_term to={4096,6,1,6,1};
          CHECK(fr_dpl_frontier_reconcile(4,hone,7,UNPOSTED,&to,&H,&P,&sent,&smj,&lag)==0&&P==7,"G1 all on one node"); }
        CHECK(fr_dpl_frontier_reconcile(4,hwrap,5000,UNPOSTED,&twrap,&H,&P,&sent,&smj,&lag)==0&&H==5000&&P==5000,"G1 metadata wrap data");
        CHECK(fr_dpl_frontier_reconcile(4,hwrap,5000,5000,&twraps,&H,&P,&sent,&smj,&lag)==0&&P==4999&&sent&&smj==4999,"G1 metadata wrap sentinel");
        /* invalid */
        CHECK(fr_dpl_frontier_reconcile(4,h52,6,UNPOSTED,&td,&H,&P,&sent,&smj,&lag)!=0,"G1 pub ahead of heads");
        CHECK(fr_dpl_frontier_reconcile(4,h52,3,UNPOSTED,&td,&H,&P,&sent,&smj,&lag)!=0,"G1 lag two rejected");
        CHECK(fr_dpl_frontier_reconcile(4,hovf,0,UNPOSTED,NULL,&H,&P,&sent,&smj,&lag)!=0,"G1 sum overflow");
        CHECK(fr_dpl_frontier_reconcile(0,h0,0,UNPOSTED,NULL,&H,&P,&sent,&smj,&lag)!=0,"G1 zero nodes");
        CHECK(fr_dpl_frontier_reconcile(513,h0,0,UNPOSTED,NULL,&H,&P,&sent,&smj,&lag)!=0,"G1 too many nodes");
        { struct fr_dpl_frontier_term bad={0,4,1,3,1}; /* sentinel meta but queue holds major3 */
          CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,&bad,&H,&P,&sent,&smj,&lag)!=0,"G1 sentinel nonterminal queue major"); }
        { struct fr_dpl_frontier_term bad={4096,3,1,4,1};
          CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,&bad,&H,&P,&sent,&smj,&lag)!=0,"G1 terminal major mismatch"); }
        { struct fr_dpl_frontier_term bad={4096,4,2,4,1};
          CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,&bad,&H,&P,&sent,&smj,&lag)!=0,"G1 target/queue node mismatch"); }
        CHECK(fr_dpl_frontier_reconcile(4,h52,5,5,&td,&H,&P,&sent,&smj,&lag)!=0,"G1 eof posted without sentinel");
        CHECK(fr_dpl_frontier_reconcile(4,h52,5,99,&ts,&H,&P,&sent,&smj,&lag)!=0,"G1 eof index wrong value");
        CHECK(fr_dpl_frontier_reconcile(4,h0,0,1,NULL,&H,&P,&sent,&smj,&lag)!=0,"G1 eof posted at H=0");
        CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,NULL,&H,&P,&sent,&smj,&lag)!=0,"G1 term required when H>0");
        CHECK(fr_dpl_frontier_reconcile(4,h0,0,UNPOSTED,&te0,&H,&P,&sent,&smj,&lag)!=0,"G1 term forbidden when H=0");
        { struct fr_dpl_frontier_term bad={4096,4,3,4,3};
          CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,&bad,&H,&P,&sent,&smj,&lag)!=0,"G1 queue node head zero"); }
        { struct fr_dpl_frontier_term bad={4096,4,1,9,1};
          CHECK(fr_dpl_frontier_reconcile(4,h52,5,UNPOSTED,&bad,&H,&P,&sent,&smj,&lag)!=0,"G1 queue major mismatch data"); }
    }

    /* ---- G2 attach derivation + identity (same production helpers) ---- */
    {
        unsigned long B; int lt; int sel2[2]={0,2};
        struct fr_dpl_attach_meta mfull={8192,4096,2,2};
        struct fr_dpl_attach_meta mpart={8192,100,2,2};
        struct fr_dpl_attach_meta mbadoff={4096,4096,2,2};
        struct fr_dpl_attach_meta mbadlen={8192,0,2,2};
        struct fr_dpl_attach_meta mbadnode={8192,4096,2,1};
        CHECK(fr_dpl_attach_derive(4096,20000,3,0,&mfull,sel2,2,&B,&lt)==0&&B==12288&&lt==2,"G2 derive full");
        CHECK(fr_dpl_attach_derive(4096,8292,3,1,&mpart,sel2,2,&B,&lt)==0&&B==8292,"G2 derive partial-final==size");
        CHECK(fr_dpl_attach_derive(4096,20000,3,0,&mpart,sel2,2,&B,&lt)!=0,"G2 partial-not-at-size rejected");
        CHECK(fr_dpl_attach_derive(4096,20000,3,0,&mbadoff,sel2,2,&B,&lt)!=0,"G2 offset discontinuity");
        CHECK(fr_dpl_attach_derive(4096,20000,3,0,&mbadlen,sel2,2,&B,&lt)!=0,"G2 zero length rejected");
        CHECK(fr_dpl_attach_derive(4096,20000,3,0,&mbadnode,sel2,2,&B,&lt)!=0,"G2 target not selected");
        CHECK(fr_dpl_attach_derive(4096,20000,3,0,NULL,sel2,2,&B,&lt)!=0,"G2 missing meta P>0");
        CHECK(fr_dpl_attach_derive(4096,20000,0,0,NULL,sel2,2,&B,&lt)==0&&B==0&&lt==-1,"G2 P=0 baseline");
        CHECK(fr_dpl_attach_derive(4096,100,1,0,&mfull,sel2,2,&B,&lt)!=0,"G2 B beyond size");
        uint64_t idv[8];
        CHECK(fr_dist_parse_identity("2049:123456:20000:1700000000:42:1700000001:7:0",idv)==0&&idv[1]==123456&&idv[7]==0,"G2 identity parse");
        CHECK(fr_dist_parse_identity("2049:123456:20000:1700000000:42:1700000001:7",idv)!=0,"G2 identity short");
        CHECK(fr_dist_parse_identity("-1:2:3:4:5:6:7:0",idv)!=0,"G2 identity negative");
        CHECK(fr_dist_parse_identity("99999999999999999999999:2:3:4:5:6:7:0",idv)!=0,"G2 identity overflow");
        CHECK(fr_dist_parse_identity("1:2:3:4:5:6:7:0:9",idv)!=0,"G2 identity extra field");
    }

    /* ---- bounds: last valid + first out-of-range ---- */
    { struct fr_dist_ctx a; memset(&a,0,sizeof a); a.capacity=4; a.next_claim=0;
      CHECK(fr_dist_alloc_claim(&a)==0&&fr_dist_alloc_claim(&a)==1&&fr_dist_alloc_claim(&a)==2&&fr_dist_alloc_claim(&a)==3,"last valid");
      CHECK(fr_dist_alloc_claim(&a)==FR_DIST_CLAIM_NONE,"first out-of-range"); }


    /* ============ M3 production backpressure + M4 EOF (actual `fr_dist_*` funcs) ============ */
    /* reset shared production state for a deterministic single-node test */
    const int GN=4; struct GlobalState gs3; memset(&gs3,0,sizeof gs3); g_state=&gs3;
    struct SharedState ss3[4]; memset(ss3,0,sizeof ss3); state=ss3; int ev3[4]={-1,-1,-1,-1}; evfd_indexer_arr=ev3;
    for(int n=0;n<GN;n++){ ss3[n].chunk_buffer_limit=4; }
    /* `Q_n` + F-NUMA1 `oldest+META_RING_SIZE/2`. claim-major independent of queue idx & `claim_node`. */
    {
        struct fr_dist_ctx z; memset(&z,0,sizeof z); z.global_num_nodes=GN; z.num_nodes=1; z.wake_r=-1; z.wake_w=-1;
        /* available capacity + inside window */
        CHECK(fr_dist_capacity_ok(&z,0,0),"cap ok empty");
        /* full per-node queue blocks THAT node (not another) */
        ss3[0].chunk_queue_head=4; ss3[0].chunk_queue_tail=0;   /* Q_n=4 >= L=4 */
        CHECK(!fr_dist_capacity_ok(&z,0,4),"full node blocks"); CHECK(fr_dist_capacity_ok(&z,1,4),"other node free");
        /* scanner consumption frees slot -> recheck */
        ss3[0].chunk_queue_tail=1; CHECK(fr_dist_capacity_ok(&z,0,4),"consume wakes"); ss3[0].chunk_queue_head=0;ss3[0].chunk_queue_tail=0;
        /* F-NUMA1 exact half-ring boundary: `current_major < oldest + META_RING_SIZE/2` */
        ss3[0].chunk_queue_head=1; ss3[0].chunk_ready_head=0; ss3[0].chunk_queue_tail=0; ss3[0].indexer_major=0; ss3[0].scan_claim_major=0;
        CHECK(fr_dist_capacity_ok(&z,0,META_RING_SIZE/2 - 1),"inside window");      /* major == oldest+HALF-1 */
        CHECK(!fr_dist_capacity_ok(&z,0,META_RING_SIZE/2),"stalls at exact half-ring"); /* major==oldest+HALF */
        /* advancing indexer/scanner progress allows resume */
        ss3[0].indexer_major=1; ss3[0].scan_claim_major=1; CHECK(fr_dist_capacity_ok(&z,0,META_RING_SIZE/2),"progress resumes");
        /* G7A regression: scanner over-claim (tail>head, Q_n<0) must NOT
           deny the restoring publish — ordinary ingest gate admits it
           (`(h-t)<limit`); denying it deadlocks against the scanner's
           meta-wait (reproduced in G7A loaded soak: h=742 t=743 Qn=-1). */
        ss3[0].chunk_queue_head=1; ss3[0].chunk_queue_tail=2; ss3[0].chunk_ready_head=1; ss3[0].indexer_major=0; ss3[0].scan_claim_major=0;
        CHECK(fr_dist_capacity_ok(&z,0,1),"scanner over-claim admits restoring publish");
        /* ...but F-NUMA1 still denies at the window boundary under over-claim */
        ss3[0].chunk_ready_head=0; ss3[0].chunk_queue_head=1; ss3[0].chunk_queue_tail=2; ss3[0].indexer_major=0; ss3[0].scan_claim_major=0;
        CHECK(!fr_dist_capacity_ok(&z,0,META_RING_SIZE/2),"over-claim still F-bounded at half-ring");
        ss3[0].chunk_queue_head=0;ss3[0].chunk_queue_tail=0;ss3[0].chunk_ready_head=0;
        /* NOT conflating claim id vs queue idx vs major vs RING_SIZE */
        ss3[0].chunk_queue_head=0;ss3[0].chunk_queue_tail=0;ss3[0].chunk_ready_head=0;ss3[0].indexer_major=0;ss3[0].scan_claim_major=0;
    }
    /* cancellation-responsive `fr_dist_wait_capacity` without holding `c->mu`. full queue + cancel -> -1. */
    {
        struct fr_dist_ctx z; memset(&z,0,sizeof z); z.global_num_nodes=GN; z.num_nodes=1; z.wake_r=-1; z.wake_w=-1;
        ss3[0].chunk_queue_head=4; ss3[0].chunk_queue_tail=0; ss3[0].chunk_buffer_limit=4;
        __atomic_store_n(&z.cancelled,1,__ATOMIC_SEQ_CST);   /* cancellation while would-wait */
        CHECK(fr_dist_wait_capacity(&z,0,4)==-1,"cancel responsive while full");
        __atomic_store_n(&z.cancelled,0,__ATOMIC_SEQ_CST); ss3[0].chunk_queue_head=0; ss3[0].chunk_queue_tail=0;
        CHECK(fr_dist_wait_capacity(&z,0,4)==0,"capacity -> 0");
    }
    /* `fr_dist_publish_locked`: ordered, out-of-order->ordered, no over-admit, actual writer target, not `claim_id%num_nodes`. */
    {
        const unsigned long N=3; int out2=memfd_new(); struct GlobalState g2; memset(&g2,0,sizeof g2); struct SharedState s2[4]; memset(s2,0,sizeof s2);
        struct GlobalState *saveg=g_state; struct SharedState *saves=state; int *savee=evfd_indexer_arr; int savei=evfd_ingest_eof;
        g_state=&g2; state=s2; evfd_indexer_arr=ev3; evfd_ingest_eof=-1; for(int n=0;n<4;n++) s2[n].chunk_buffer_limit=4;
        int in2[2]; CHECK(pipe(in2)==0,"p2"); struct fr_dist_ctx z; memset(&z,0,sizeof z);
        z.global_num_nodes=4; z.num_nodes=2; z.capacity=N; z.total_claims=N; z.next_publish=0; z.last_target=-1; z.wake_r=-1; z.wake_w=-1;
        z.claim_done=calloc(N,sizeof(int)); z.claim_off=calloc(N,sizeof(unsigned long)); z.claim_len=calloc(N,sizeof(unsigned long)); z.claim_node=calloc(N,sizeof(int));
        CHECK(pthread_mutex_init(&z.mu,NULL)==0,"m");CHECK(pthread_cond_init(&z.cv_publish,NULL)==0&&pthread_cond_init(&z.cv_done,NULL)==0&&pthread_cond_init(&z.cv_input,NULL)==0,"c");
        /* out-of-order completion: claim 1,2 done before 0; ordered cannot pass earlier */
        z.claim_off[0]=0;z.claim_len[0]=4;z.claim_node[0]=1;   /* born-local writer node 1 */
        z.claim_off[1]=4;z.claim_len[1]=4;z.claim_node[1]=3;   /* writer node 3 */
        z.claim_off[2]=8;z.claim_len[2]=4;z.claim_node[2]=1;
        z.claim_done[1]=1; z.claim_done[2]=1;
        pthread_mutex_lock(&z.mu); fr_dist_publish_locked(&z,z.num_nodes); pthread_mutex_unlock(&z.mu);
        CHECK(z.next_publish==0,"blocked on earlier incomplete");   /* claim 0 incomplete; nothing published */
        /* now complete claim 0; ordered publish drains 0,1,2 in order */
        z.claim_done[0]=1; pthread_mutex_lock(&z.mu); fr_dist_publish_locked(&z,z.num_nodes); pthread_mutex_unlock(&z.mu);
        CHECK(z.next_publish==N&&z.published_count==N,"ordered drain after earlier complete");
        /* ordered major + `raw_off=i*Q` contiguous + `actual writer` target (NOT `i%num_nodes`) + `q_idx` per node */
        CHECK(g2.meta_ring[0].major_id==0&&g2.meta_ring[1].major_id==1&&g2.meta_ring[2].major_id==2,"ordered major");
        CHECK(g2.meta_ring[0].raw_offset==0&&g2.meta_ring[1].raw_offset==4&&g2.meta_ring[2].raw_offset==8,"raw_off=i*Q");
        CHECK(g2.meta_ring[0].target_node==1&&g2.meta_ring[1].target_node==3&&g2.meta_ring[2].target_node==1,"target==writer; no modulo");
        CHECK(s2[1].chunk_queue_head==2&&s2[3].chunk_queue_head==1,"per-node q_idx; not claim id");
        /* no over-admit beyond `Q_n<current_buffer_limit` */
        CHECK(s2[1].chunk_queue_head - s2[1].chunk_queue_tail <= 4 && s2[3].chunk_queue_head - s2[3].chunk_queue_tail <= 4,"no over-admit");
        /* `ingest_publish_idx` tracks `major+1`; ordered */
        CHECK(g2.ingest_publish_idx==N,"ingest_publish_idx==major+1");
        /* `last_target` for ordinary EOF */
        CHECK(z.last_target==1,"last_target recorded");
        /* ===== M4 EOF ===== */
        uint64_t total_before=g2.ingest_publish_idx;
        pthread_mutex_lock(&z.mu); fr_dist_publish_eof(&z); pthread_mutex_unlock(&z.mu);
        uint64_t cur=N; int last=z.last_target; int tgt=(last==-1)?0:((last+1)%4);
        struct ChunkMeta *eof=&g2.meta_ring[cur&META_RING_MASK];
        CHECK(eof->raw_length==0&&eof->raw_offset==z.total_acquired,"meta_eof raw_length=0");   /* raw_length 0 sentinel */
        CHECK(eof->major_id==cur,"meta_eof major==current_major"); CHECK(eof->target_node==(uint32_t)tgt,"ordinary target_node_eof");
        CHECK(eof->actual_end==0&&eof->cum_lines==0,"eof fields");
        CHECK(g2.ingest_publish_idx==cur+1,"ingest_publish_idx major+1"); CHECK(g2.ingest_eof_idx==cur+1,"ingest_eof_idx=current_major after++");
        CHECK(z.next_publish==N&&z.published_count==N,"EOF not a data claim; next_publish unchanged");
        (void)total_before;
        close(out2);close(in2[0]);close(in2[1]);free(z.claim_done);free(z.claim_off);free(z.claim_len);free(z.claim_node);
        pthread_mutex_destroy(&z.mu);pthread_cond_destroy(&z.cv_publish);pthread_cond_destroy(&z.cv_done);pthread_cond_destroy(&z.cv_input);
        g_state=saveg; state=saves; evfd_indexer_arr=savee; evfd_ingest_eof=savei;
    }
    /* cancellation/failure never publishes successful EOF. */
    {
        struct fr_dist_ctx z; memset(&z,0,sizeof z); z.global_num_nodes=4; z.num_nodes=1; z.wake_r=-1; z.wake_w=-1;
        struct GlobalState g4; memset(&g4,0,sizeof g4); struct SharedState s4[4]; memset(s4,0,sizeof s4);
        struct GlobalState *sg=g_state; struct SharedState *ss=state; g_state=&g4; state=s4;
        CHECK(pthread_mutex_init(&z.mu,NULL)==0,"m4");
        uint64_t before=g4.ingest_publish_idx; __atomic_store_n(&z.failed,1,__ATOMIC_SEQ_CST);
        pthread_mutex_lock(&z.mu); fr_dist_publish_eof(&z); pthread_mutex_unlock(&z.mu);
        CHECK(g4.ingest_publish_idx==before&&g4.ingest_eof_idx==0,"no successful EOF on failure");
        pthread_mutex_destroy(&z.mu); g_state=sg; state=ss;
    }

    close(outfd); close(inpipe[0]); close(c.wake_r); close(c.wake_w);
    free(c.claim_done);free(c.claim_off);free(c.claim_len);free(c.claim_node);
    pthread_cond_destroy(&c.cv_input);pthread_cond_destroy(&c.cv_publish);pthread_cond_destroy(&c.cv_done);pthread_mutex_destroy(&c.mu);

    if(fails==0){ printf("ALL DPL STANDALONE CORE CHECKS PASSED\n"); return 0; }
    fprintf(stderr,"%d FAILURES\n",fails); return 1;
}
