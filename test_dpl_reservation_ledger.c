/* Standalone tests for isolated ledger. No production integration. */
#include "dpl_reservation_ledger.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <assert.h>

static int fails=0;
#define CHECK(c) do{ if(!(c)){ fprintf(stderr,"FAIL %s:%d %s\n",__FILE__,__LINE__,#c); fails++; } }while(0)

/* invariant verification */
static void inv(struct dpl_ledger *l){ CHECK(dpl_ledger_check_invariants(l)==DPL_OK); }

/* 1 single-node */
static void t1(void){ struct dpl_ledger l; CHECK(dpl_ledger_init(&l,1,4,16)==DPL_OK); uint64_t id=99; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(id==0); CHECK(l.U==1&&l.U_n[0]==1&&l.R==1&&l.next_claim==1); inv(&l); dpl_ledger_destroy(&l); }

/* 2 per-node capacity exhaustion */
static void t2(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,2,16); uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_ERR_FULL); CHECK(l.next_claim==2&&l.U==2); inv(&l); dpl_ledger_destroy(&l); }

/* 3 global claim-descriptor exhaustion */
static void t3(void){ struct dpl_ledger l; dpl_ledger_init(&l,4,4,2); uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_admit(&l,1,1,&id)==DPL_OK); CHECK(l.R==2); CHECK(dpl_ledger_admit(&l,2,2,&id)==DPL_ERR_FULL); CHECK(l.next_claim==2); inv(&l); dpl_ledger_destroy(&l); }

/* 4 failed admission no leak/no id */
static void t4(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,1,4); uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); uint64_t before=l.next_claim; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_ERR_FULL); CHECK(l.next_claim==before&&l.U==1&&l.R==1); CHECK(dpl_ledger_set_limit(&l,1)==DPL_OK); inv(&l); dpl_ledger_destroy(&l); }

/* 5 two-node independent */
static void t5(void){ struct dpl_ledger l; dpl_ledger_init(&l,2,1,4); uint64_t id; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(dpl_ledger_admit(&l,1,1,&id)==DPL_OK); CHECK(l.U_n[0]==1&&l.U_n[1]==1&&l.U==2); inv(&l); dpl_ledger_destroy(&l); }

/* shared concurrency stress */
struct thread_arg { struct dpl_ledger *l; unsigned node; int iters; int do_resolve; };
static void *admit_worker(void *p){ struct thread_arg *a=p; uint64_t id; for(int i=0;i<a->iters;i++){ if(dpl_ledger_admit(a->l,a->node,a->node,&id)==DPL_OK){ /* no external callback in stress admission */ } } return NULL; }

/* 6 concurrent exact capacity boundary */
static void t6(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,8,8); pthread_t th[16]; struct thread_arg a={.l=&l,.node=0,.iters=1}; for(int i=0;i<16;i++) pthread_create(&th[i],NULL,admit_worker,&a); for(int i=0;i<16;i++) pthread_join(th[i],NULL); CHECK(l.U<=8); CHECK(l.next_claim==l.U); inv(&l); dpl_ledger_destroy(&l); }

/* 7 materialization out of order */
static void t7(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t a,b; dpl_ledger_admit(&l,0,0,&a); dpl_ledger_admit(&l,0,0,&b); CHECK(dpl_ledger_materialize(&l,b)==DPL_OK); CHECK(l.claims[b%8].state==DPL_CLAIM_MATERIALIZED); CHECK(l.claims[a%8].state==DPL_CLAIM_RESERVED); inv(&l); dpl_ledger_destroy(&l); }

/* 8 ordered publication waits earliest */
static void t8(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t a,b; dpl_ledger_admit(&l,0,0,&a); dpl_ledger_admit(&l,0,0,&b); dpl_ledger_materialize(&l,b); dpl_ledger_set_queue(&l,0,0); CHECK(dpl_ledger_publish_begin(&l,b,0,0,4)==DPL_ERR_ORDER); /* later can't */ dpl_ledger_materialize(&l,a); CHECK(dpl_ledger_publish_begin(&l,a,0,0,4)==DPL_OK); CHECK(dpl_ledger_publish_fail(&l,a)==DPL_OK); /* resolve in-flight */ CHECK(dpl_ledger_abort(&l)==DPL_OK); inv(&l); CHECK(dpl_ledger_destroy(&l)==DPL_OK); }

/* 9 out-of-order cancellation */
static void t9(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t a,b; dpl_ledger_admit(&l,0,0,&a); dpl_ledger_admit(&l,0,0,&b); CHECK(dpl_ledger_cancel(&l,b)==DPL_OK); CHECK(l.U==1); CHECK(dpl_ledger_resolve_cancelled(&l,b)==DPL_ERR_ORDER); /* earlier unresolved */ inv(&l); dpl_ledger_destroy(&l); }

/* 10 cancelled descriptor retained until ordered */
static void t10(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t a,b; dpl_ledger_admit(&l,0,0,&a); dpl_ledger_admit(&l,0,0,&b); dpl_ledger_cancel(&l,b); CHECK(l.claims[b%8].state==DPL_CLAIM_CANCELLED&&l.R==2); CHECK(dpl_ledger_admit(&l,0,0,&a)==DPL_OK); /* slot not reused */ dpl_ledger_destroy(&l); }

/* 11 claim slot reuse after resolution */
static void t11(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,1); uint64_t id; dpl_ledger_admit(&l,0,0,&id); dpl_ledger_materialize(&l,id); dpl_ledger_publish_begin(&l,id,0,0,4); CHECK(dpl_ledger_publish_success(&l,id)==DPL_OK); CHECK(l.R==0&&l.next_publish==1); CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); CHECK(id==1); inv(&l); dpl_ledger_destroy(&l); }

/* 12 no double token release */
static void t12(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t id; dpl_ledger_admit(&l,0,0,&id); dpl_ledger_cancel(&l,id); CHECK(dpl_ledger_cancel(&l,id)==DPL_ERR_INVALID); CHECK(l.U==0&&l.U_n[0]==0); dpl_ledger_resolve_cancelled(&l,id); CHECK(dpl_ledger_resolve_cancelled(&l,id)==DPL_ERR_ORDER); inv(&l); dpl_ledger_destroy(&l); }

/* 13 dynamic limit decrease below Q+U */
static void t13(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,8,8); uint64_t id; dpl_ledger_set_queue(&l,0,2); CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_OK); dpl_ledger_admit(&l,0,0,&id); dpl_ledger_admit(&l,0,0,&id); /* Q=2+U=3=5 */ CHECK(dpl_ledger_set_limit(&l,4)==DPL_OK); /* L'=4 < Q+U=5 */ CHECK(l.U==3); CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_ERR_FULL); CHECK(l.U==3); inv(&l); dpl_ledger_destroy(&l); }

/* 14 publication allowed Q<L despite Q+U>=L */
static void t14(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,8,8); uint64_t a,b; dpl_ledger_set_queue(&l,0,2); CHECK(dpl_ledger_admit(&l,0,0,&a)==DPL_OK); CHECK(dpl_ledger_admit(&l,0,0,&b)==DPL_OK); CHECK(l.U==2); CHECK(2+l.U>=4); /* Q+U_n=4>=L */ dpl_ledger_set_limit(&l,4); dpl_ledger_materialize(&l,a); CHECK(dpl_ledger_publish_begin(&l,a,0,2,4)==DPL_OK); /* Q=2<L=4 despite Q+U_n>=L */ CHECK(dpl_ledger_publish_fail(&l,a)==DPL_OK); /* resolve in-flight */ CHECK(dpl_ledger_abort(&l)==DPL_OK); inv(&l); CHECK(dpl_ledger_destroy(&l)==DPL_OK); }

/* 15 publication blocked Q>=L */
static void t15(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,8,8); uint64_t id; dpl_ledger_admit(&l,0,0,&id); /* Q=0,L=8 admit */ dpl_ledger_materialize(&l,id); dpl_ledger_set_limit(&l,4); dpl_ledger_set_queue(&l,0,4); CHECK(dpl_ledger_publish_begin(&l,id,0,4,4)==DPL_ERR_BLOCKED); CHECK(l.U==1&&l.U_n[0]==1); inv(&l); dpl_ledger_destroy(&l); }

/* 16 publication success transfers */
static void t16(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t id; dpl_ledger_admit(&l,0,0,&id); dpl_ledger_materialize(&l,id); dpl_ledger_set_queue(&l,0,0); dpl_ledger_publish_begin(&l,id,0,0,4); CHECK(l.U==1&&l.U_n[0]==1); CHECK(dpl_ledger_publish_success(&l,id)==DPL_OK); CHECK(l.U==0&&l.U_n[0]==0&&l.R==0); inv(&l); dpl_ledger_destroy(&l); }

/* 17 publication failure retains reservation */
static void t17(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t id; dpl_ledger_admit(&l,0,0,&id); dpl_ledger_materialize(&l,id); dpl_ledger_set_queue(&l,0,0); dpl_ledger_publish_begin(&l,id,0,0,4); CHECK(dpl_ledger_publish_fail(&l,id)==DPL_OK); CHECK(l.U==1&&l.U_n[0]==1&&l.claims[id%8].state==DPL_CLAIM_MATERIALIZED); /* recoverable */ CHECK(dpl_ledger_cancel(&l,id)==DPL_OK); CHECK(l.U==0); dpl_ledger_resolve_cancelled(&l,id); inv(&l); dpl_ledger_destroy(&l); }

/* 18 claim-ID overflow */
static void t18(void){ struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); l.next_claim=UINT64_MAX; l.next_publish=UINT64_MAX; l.R=0; uint64_t id=0; CHECK(dpl_ledger_admit(&l,0,0,&id)==DPL_ERR_OVERFLOW); CHECK(l.next_claim==UINT64_MAX&&l.U==0&&l.R==0); dpl_ledger_destroy(&l); }

/* 19 multiple simultaneous nodes */
static void t19(void){ struct dpl_ledger l; dpl_ledger_init(&l,4,4,16); uint64_t id; for(unsigned n=0;n<4;n++) CHECK(dpl_ledger_admit(&l,n,n,&id)==DPL_OK); CHECK(l.U==4); for(unsigned n=0;n<4;n++) CHECK(l.U_n[n]==1); inv(&l); dpl_ledger_destroy(&l); }

/* 20 stress concurrent admit/materialize/cancel/resolve; invariants */
struct stress_arg { struct dpl_ledger *l; unsigned node; int iters; };
static void *stress_worker(void *p){ struct stress_arg *a=p; uint64_t id; for(int i=0;i<a->iters;i++){ if(dpl_ledger_admit(a->l,a->node,a->node,&id)==DPL_OK){ if((i&1)==0){ dpl_ledger_materialize(a->l,id); dpl_ledger_set_queue(a->l,a->node,0); if(dpl_ledger_publish_begin(a->l,id,a->node,0,a->l->L_max)==DPL_OK) dpl_ledger_publish_success(a->l,id); else dpl_ledger_cancel(a->l,id); } else { dpl_ledger_cancel(a->l,id); } } } return NULL; }

int main(void){
    t1();t2();t3();t4();t5();t6();t7();t8();t9();t10();t11();t12();t13();t14();t15();t16();t17();t18();t19();
    /* ordered drain after out-of-order for test 9 completeness */
    { struct dpl_ledger l; dpl_ledger_init(&l,1,4,8); uint64_t a,b; dpl_ledger_admit(&l,0,0,&a); dpl_ledger_admit(&l,0,0,&b); dpl_ledger_cancel(&l,b); dpl_ledger_cancel(&l,a); dpl_ledger_resolve_cancelled(&l,a); dpl_ledger_resolve_cancelled(&l,b); CHECK(l.next_publish==2&&l.R==0); inv(&l); dpl_ledger_destroy(&l); }
    /* 20 stress */
    { struct dpl_ledger l; dpl_ledger_init(&l,4,8,64); pthread_t th[16]; struct stress_arg args[16]; unsigned nodes=4; for(int i=0;i<16;i++){ args[i].l=&l; args[i].node=(unsigned)((unsigned)i % nodes); args[i].iters=200; pthread_create(&th[i],NULL,stress_worker,&args[i]); } for(int i=0;i<16;i++) pthread_join(th[i],NULL); inv(&l); dpl_ledger_destroy(&l); }
    if(fails==0){ printf("OK all ledger tests passed (20 + invariants)\n"); return 0; }
    fprintf(stderr,"%d failures\n",fails); return 1;
}
