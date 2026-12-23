#define _POSIX_C_SOURCE 200809L
#include "videoroll/egress_resolver_stage.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do {if(!(x)){fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#x);exit(1);}}while(0)
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t gate;
    unsigned int entered;
    unsigned int returned;
    bool allow_first;
    bool allow_second;
} fixture;

static void init(fixture *f){
    memset(f,0,sizeof(*f));
    CHECK(pthread_mutex_init(&f->lock,NULL)==0);CHECK(pthread_cond_init(&f->gate,NULL)==0);
}
static void finish(fixture *f){
    pthread_cond_destroy(&f->gate);pthread_mutex_destroy(&f->lock);
}
static struct sockaddr_storage address(const char *text,uint16_t port){
    struct sockaddr_storage out={0};
    struct sockaddr_in v4={.sin_family=AF_INET,.sin_port=htons(port)};
    if(inet_pton(AF_INET,text,&v4.sin_addr)==1){memcpy(&out,&v4,sizeof(v4));return out;}
    struct sockaddr_in6 v6={.sin6_family=AF_INET6,.sin6_port=htons(port)};
    CHECK(inet_pton(AF_INET6,text,&v6.sin6_addr)==1);memcpy(&out,&v6,sizeof(v6));return out;
}
/* No DNS, no network. Only synthetic addresses and deterministic gates. */
static bool resolve(const char *host,uint16_t port,struct sockaddr_storage *answers,size_t capacity,size_t *count,void *argument){
    fixture *f=argument;
    CHECK(port==443U&&capacity==VR_EGRESS_ADDRESS_LIMIT);
    pthread_mutex_lock(&f->lock);++f->entered;
    if(!strcmp(host,"first.example"))while(!f->allow_first)pthread_cond_wait(&f->gate,&f->lock);
    if(!strcmp(host,"second.example"))while(!f->allow_second)pthread_cond_wait(&f->gate,&f->lock);
    ++f->returned;pthread_mutex_unlock(&f->lock);
    if(!strcmp(host,"fail.example"))return false;
    if(!strcmp(host,"empty.example")){*count=0;return true;}
    if(!strcmp(host,"overflow.example")){*count=capacity+1U;return true;}
    answers[0]=address("2606:4700:4700::1111",port);
    answers[1]=address(!strcmp(host,"mixed.example")?"127.0.0.1":"8.8.8.8",
                       !strcmp(host,"wrongport.example")?80U:port);
    *count=2U;return true;
}
static void nap(void){const struct timespec t={.tv_nsec=2000000L};nanosleep(&t,NULL);}
static unsigned int entered(fixture *f){pthread_mutex_lock(&f->lock);unsigned int n=f->entered;pthread_mutex_unlock(&f->lock);return n;}
static unsigned int returned(fixture *f){pthread_mutex_lock(&f->lock);unsigned int n=f->returned;pthread_mutex_unlock(&f->lock);return n;}
static void await_entered(fixture *f,unsigned int expected){
    int64_t limit=vr_egress_resolver_now_ms()+3000;
    while(entered(f)<expected&&vr_egress_resolver_now_ms()<limit)nap();
    CHECK(entered(f)==expected);
}
static void await_slots(vr_egress_resolver_pool *pool,unsigned int expected){
    int64_t limit=vr_egress_resolver_now_ms()+3000;
    while(vr_egress_resolver_inflight(pool)!=expected&&vr_egress_resolver_now_ms()<limit)nap();
    CHECK(vr_egress_resolver_inflight(pool)==expected);
}
static void release_gate(fixture *f,bool first){
    pthread_mutex_lock(&f->lock);
    if(first)f->allow_first=true;else f->allow_second=true;
    pthread_cond_broadcast(&f->gate);pthread_mutex_unlock(&f->lock);
}
static vr_egress_target parse(const char *url){
    vr_egress_target target;vr_egress_rejection error;
    CHECK(vr_egress_target_candidate(url,strlen(url),&target,&error));return target;
}
static vr_egress_resolve_state poll_until(vr_egress_resolver_job *job,struct sockaddr_storage *selected,vr_egress_rejection *error){
    int64_t limit=vr_egress_resolver_now_ms()+5000;
    vr_egress_resolve_state state;
    while((state=vr_egress_resolver_poll(job,selected,error))==VR_EGRESS_RESOLVE_PENDING&&
          vr_egress_resolver_now_ms()<limit)nap();
    CHECK(state!=VR_EGRESS_RESOLVE_PENDING);return state;
}
static vr_egress_resolver_job *submit(vr_egress_resolver_pool *pool,const char *url,int64_t ms,vr_egress_resolve_state expected){
    vr_egress_target target=parse(url);
    vr_egress_resolver_job *job=NULL;
    CHECK(vr_egress_resolver_submit(pool,&target,vr_egress_resolver_now_ms()+ms,&job)==expected);
    CHECK((job!=NULL)==(expected==VR_EGRESS_RESOLVE_PENDING||expected==VR_EGRESS_RESOLVE_OK));return job;
}
int main(void){
    fixture f;init(&f);
    CHECK(!vr_egress_resolver_pool_create(0,resolve,&f));
    CHECK(!vr_egress_resolver_pool_create(17,resolve,&f));
    CHECK(!vr_egress_resolver_pool_create(1,NULL,&f));
    vr_egress_resolver_pool *pool=vr_egress_resolver_pool_create(2,resolve,&f);CHECK(pool);
    vr_egress_resolver_job *a=submit(pool,"https://first.example/",10000,VR_EGRESS_RESOLVE_PENDING);
    vr_egress_resolver_job *b=submit(pool,"https://second.example/",1500,VR_EGRESS_RESOLVE_PENDING);
    await_entered(&f,2U);CHECK(vr_egress_resolver_inflight(pool)==2U);
    CHECK(!submit(pool,"https://third.example/",5000,VR_EGRESS_RESOLVE_BUSY));
    struct sockaddr_storage selected;vr_egress_rejection error;
    vr_egress_resolver_cancel(a);
    CHECK(vr_egress_resolver_poll(a,&selected,&error)==VR_EGRESS_RESOLVE_CANCELLED&&selected.ss_family==0);
    vr_egress_resolver_job_release(a); /* caller gone, callback still gated */
    CHECK(vr_egress_resolver_inflight(pool)==2U&&returned(&f)==0U);
    CHECK(poll_until(b,&selected,&error)==VR_EGRESS_RESOLVE_TIMEOUT&&selected.ss_family==0);
    CHECK(vr_egress_resolver_inflight(pool)==2U&&returned(&f)==0U);
    CHECK(!submit(pool,"https://third.example/",5000,VR_EGRESS_RESOLVE_BUSY));
    /* A canonical public literal needs no DNS slot or callback; still only
     * a candidate for future pinning, not a network permit. */
    vr_egress_resolver_job *literal=submit(pool,"https://8.8.8.8/",5000,VR_EGRESS_RESOLVE_OK);
    CHECK(vr_egress_resolver_poll(literal,&selected,&error)==VR_EGRESS_RESOLVE_OK&&selected.ss_family==AF_INET);
    vr_egress_resolver_job_release(literal);
    CHECK(entered(&f)==2U&&vr_egress_resolver_inflight(pool)==2U);
    release_gate(&f,true);await_slots(pool,1U);CHECK(returned(&f)==1U);
    vr_egress_resolver_job *c=submit(pool,"https://third.example/",5000,VR_EGRESS_RESOLVE_PENDING);
    CHECK(poll_until(c,&selected,&error)==VR_EGRESS_RESOLVE_OK&&selected.ss_family==AF_INET6);
    vr_egress_resolver_job_release(c);await_slots(pool,1U);CHECK(returned(&f)==2U);
    CHECK(vr_egress_resolver_poll(b,&selected,&error)==VR_EGRESS_RESOLVE_TIMEOUT); /* remains timeout */
    CHECK(!vr_egress_resolver_pool_destroy(pool));
    vr_egress_resolver_pool_stop(pool);
    CHECK(!submit(pool,"https://third.example/",5000,VR_EGRESS_RESOLVE_STOPPING));
    CHECK(!vr_egress_resolver_pool_drain(pool,vr_egress_resolver_now_ms()+30));
    CHECK(!vr_egress_resolver_pool_destroy(pool)&&returned(&f)==2U);
    release_gate(&f,false);
    CHECK(vr_egress_resolver_pool_drain(pool,vr_egress_resolver_now_ms()+3000));
    CHECK(returned(&f)==3U&&vr_egress_resolver_pool_destroy(pool));
    /* Caller may retain a detached result after pool and fixture gone. */
    finish(&f);
    CHECK(vr_egress_resolver_poll(b,&selected,&error)==VR_EGRESS_RESOLVE_TIMEOUT);
    vr_egress_resolver_job_release(b);
    puts("PASS blocked callbacks retain actual slots after caller cancel/deadline, bounded drain refuses premature free, late results expire");

    fixture g;init(&g);pool=vr_egress_resolver_pool_create(1,resolve,&g);CHECK(pool);
    const char *bad[]={"https://mixed.example/","https://wrongport.example/","https://empty.example/","https://overflow.example/","https://fail.example/"};
    for(size_t i=0;i<sizeof(bad)/sizeof(bad[0]);i++){
        vr_egress_resolver_job *job=submit(pool,bad[i],5000,VR_EGRESS_RESOLVE_PENDING);
        CHECK(poll_until(job,&selected,&error)==VR_EGRESS_RESOLVE_DENIED&&selected.ss_family==0&&error.status==403U);
        vr_egress_resolver_job_release(job);await_slots(pool,0U);
    }
    vr_egress_target target=parse("https://example.com/");
    target.port=80U;
    vr_egress_resolver_job *invalid=NULL;
    CHECK(vr_egress_resolver_submit(pool,&target,vr_egress_resolver_now_ms()+5000,&invalid)==VR_EGRESS_RESOLVE_DENIED&&!invalid);
    target=parse("https://example.com/");
    CHECK(vr_egress_resolver_submit(pool,&target,vr_egress_resolver_now_ms(),&invalid)==VR_EGRESS_RESOLVE_TIMEOUT&&!invalid);
    CHECK(vr_egress_resolver_submit(pool,&target,vr_egress_resolver_now_ms()+61000,&invalid)==VR_EGRESS_RESOLVE_DENIED&&!invalid);
    vr_egress_resolver_job *d=submit(pool,"https://first.example/",10000,VR_EGRESS_RESOLVE_PENDING);
    await_entered(&g,6U);vr_egress_resolver_pool_stop(pool);
    CHECK(vr_egress_resolver_poll(d,&selected,&error)==VR_EGRESS_RESOLVE_CANCELLED&&selected.ss_family==0);
    CHECK(!vr_egress_resolver_pool_drain(pool,vr_egress_resolver_now_ms()+30));
    release_gate(&g,true);CHECK(vr_egress_resolver_pool_drain(pool,vr_egress_resolver_now_ms()+3000));
    CHECK(vr_egress_resolver_pool_destroy(pool));finish(&g);
    CHECK(vr_egress_resolver_poll(d,&selected,&error)==VR_EGRESS_RESOLVE_CANCELLED);
    vr_egress_resolver_job_release(d);
    puts("PASS fixture DNS mixed/non-global/wrong-port/empty/excess/failure and tampered target denied; stop cancels job, ownership survives pool destruction");

    fixture h;init(&h);pool=vr_egress_resolver_pool_create(16,resolve,&h);CHECK(pool);
    vr_egress_resolver_job *jobs[16];
    for(size_t i=0;i<16U;i++)jobs[i]=submit(pool,"https://first.example/",10000,VR_EGRESS_RESOLVE_PENDING);
    await_entered(&h,16U);CHECK(vr_egress_resolver_inflight(pool)==16U);
    CHECK(!submit(pool,"https://third.example/",5000,VR_EGRESS_RESOLVE_BUSY));
    vr_egress_resolver_pool_stop(pool);
    for(size_t i=0;i<16U;i++){
        CHECK(vr_egress_resolver_poll(jobs[i],&selected,&error)==VR_EGRESS_RESOLVE_CANCELLED);
        vr_egress_resolver_job_release(jobs[i]);
    }
    CHECK(vr_egress_resolver_inflight(pool)==16U&&!vr_egress_resolver_pool_drain(pool,vr_egress_resolver_now_ms()+30));
    release_gate(&h,true);
    CHECK(vr_egress_resolver_pool_drain(pool,vr_egress_resolver_now_ms()+3000)&&returned(&h)==16U);
    CHECK(vr_egress_resolver_pool_destroy(pool));finish(&h);
    puts("PASS exact 16 actual resolver slots, 17th refused, shutdown retains all until unblock");
    return 0;
}
