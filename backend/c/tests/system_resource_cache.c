#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_cache.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
/* Fixtures use only synthetic tokens. Atomic counters permit observing
 * real worker occupancy; barriers intentionally ignore cancellation to
 * prove no premature capacity release or late cache publication. */
typedef struct {
    atomic_int_fast64_t now;
    atomic_uint nv_calls,full_calls,entered;
    atomic_bool nv_block,full_block,fail_full,fail_nv,null_nv;
} fixture;
static void sleep_ms(long ms){struct timespec t={.tv_sec=ms/1000L,.tv_nsec=ms%1000L*1000000L};(void)nanosleep(&t,NULL);}
static int64_t clock_ms(void *arg){return atomic_load(&((fixture*)arg)->now);}
static void set_time(fixture *f,int64_t now){atomic_store(&f->now,now);}
static bool nv_cb(void *arg,const atomic_bool *cancelled,vr_resource_nvidia_token *out){
    (void)cancelled;fixture *f=arg;unsigned int n=atomic_fetch_add(&f->nv_calls,1U)+1U;
    atomic_store(&f->entered,1U);
    while(atomic_load(&f->nv_block))sleep_ms(1);
    *out=(vr_resource_nvidia_token){atomic_load(&f->null_nv),n};
    return !atomic_load(&f->fail_nv);
}
static bool full_cb(void *arg,const char *key,const atomic_bool *cancelled,vr_resource_nvidia_token nv,uint64_t *out){
    (void)cancelled;(void)key;(void)nv;fixture *f=arg;unsigned int n=atomic_fetch_add(&f->full_calls,1U)+1U;
    atomic_store(&f->entered,2U);
    while(atomic_load(&f->full_block))sleep_ms(1);
    *out=n;return !atomic_load(&f->fail_full);
}
static void reset(fixture *f){
    atomic_init(&f->now,0);atomic_init(&f->nv_calls,0U);atomic_init(&f->full_calls,0U);atomic_init(&f->entered,0U);
    atomic_init(&f->nv_block,false);atomic_init(&f->full_block,false);atomic_init(&f->fail_full,false);atomic_init(&f->fail_nv,false);atomic_init(&f->null_nv,false);
}
static vr_resource_cache_job *submit(vr_resource_cache *c,const char *key,uint32_t timeout){
    vr_resource_cache_state status;vr_resource_cache_job *job=vr_resource_cache_submit(c,key,timeout,&status);
    assert(job&&status==VR_RESOURCE_PENDING);return job;
}
static vr_resource_cache_state wait_job(vr_resource_cache_job *job,fixture *f,vr_resource_snapshot_token *out){
    for(unsigned int i=0;i<3000U;++i){
        vr_resource_cache_state status=vr_resource_cache_poll(job,clock_ms(f),out);
        if(status!=VR_RESOURCE_PENDING)return status;
        sleep_ms(1);
    }
    assert(!"job timed out in test");return VR_RESOURCE_FAILED;
}
static void wait_enter(fixture *f,unsigned int which){
    for(unsigned int i=0;i<3000U;++i){if(atomic_load(&f->entered)==which)return;sleep_ms(1);}
    assert(!"fixture did not enter");
}
static vr_resource_snapshot_token get(vr_resource_cache *c,fixture *f,const char *key){
    vr_resource_cache_job *job=submit(c,key,10000U);vr_resource_snapshot_token out;
    assert(wait_job(job,f,&out)==VR_RESOURCE_OK);vr_resource_cache_job_free(job);return out;
}
static void done(vr_resource_cache *c){
    vr_resource_cache_stop(c);assert(vr_resource_cache_wait_stopped(c,3000U));assert(vr_resource_cache_destroy(c));
}
static void counts(fixture *f,unsigned int full,unsigned int nv){
    assert(atomic_load(&f->full_calls)==full&&atomic_load(&f->nv_calls)==nv);
}
typedef struct {vr_resource_cache *c;fixture *f;atomic_uint *ready;vr_resource_snapshot_token value;} client;
static void *concurrent_client(void *arg){
    client *q=arg;vr_resource_cache_job *job=submit(q->c,"shared",10000U);
    atomic_fetch_add(q->ready,1U);assert(wait_job(job,q->f,&q->value)==VR_RESOURCE_OK);
    vr_resource_cache_job_free(job);return NULL;
}
static int sequence(void){
    fixture f;reset(&f);vr_resource_cache *c=vr_resource_cache_create(8U,clock_ms,nv_cb,full_cb,&f);assert(c);
    struct {int64_t now;const char *key;bool null_nv;} steps[]={
        {0,NULL,false},{2999,NULL,false},{3000,NULL,false},{3001,"",false},{3001,"",false},{3001,NULL,false},
        {9999,"D128",false},{10000,"D128",false},{10000,"D129",false},{20000,"D129",true},
        {20001,"D128",true},{23001,"D128",true},{23001,"D128",true},{29999,"X",false},{30000,"Y",false}
    };
    for(size_t i=0;i<sizeof(steps)/sizeof(steps[0]);++i){
        set_time(&f,steps[i].now);atomic_store(&f.null_nv,steps[i].null_nv);
        vr_resource_snapshot_token v=get(c,&f,steps[i].key);
        printf("%llu %llu %d\n",(unsigned long long)v.token,(unsigned long long)v.nvidia.token,v.nvidia.is_null?1:0);
    }
    done(c);return 0;
}
typedef struct {
    fixture base;atomic_bool oversized;atomic_int_fast64_t delay_stamp;
} json_fixture;
static bool owned_cb(void *arg,const char *key,int64_t deadline,const atomic_bool *cancelled,char **out){
    (void)cancelled;(void)key;(void)deadline;json_fixture *f=arg;
    unsigned n=atomic_fetch_add(&f->base.full_calls,1U)+1U;atomic_store(&f->base.entered,2U);
    while(atomic_load(&f->base.full_block))sleep_ms(1);
    atomic_fetch_add(&f->base.now,atomic_load(&f->delay_stamp));
    if(atomic_load(&f->oversized)){*out=malloc(65538U);assert(*out);memset(*out,'x',65537U);(*out)[65537]=0;}
    else{*out=malloc(64U);assert(*out);snprintf(*out,64U,"{\"sample\":%u}",n);}
    return !atomic_load(&f->base.fail_full);
}
static vr_resource_cache_state owned_wait(vr_resource_cache_job *job,json_fixture *f,vr_resource_json_snapshot **out){
    for(unsigned i=0;i<3000U;++i){
        vr_resource_cache_state s=vr_resource_cache_poll_json(job,clock_ms(&f->base),out);
        if(s!=VR_RESOURCE_PENDING)return s;
        sleep_ms(1);
    }
    assert(!"owned wait timeout");return VR_RESOURCE_FAILED;
}
static vr_resource_json_snapshot *owned_get(vr_resource_cache *c,json_fixture *f,const char *key){
    vr_resource_cache_job *job=submit(c,key,10000U);vr_resource_json_snapshot *value=NULL;
    assert(vr_resource_cache_poll(job,clock_ms(&f->base),NULL)==VR_RESOURCE_FAILED);
    assert(owned_wait(job,f,&value)==VR_RESOURCE_OK&&value);vr_resource_cache_job_free(job);return value;
}
static void owned_test(void){
    json_fixture f;reset(&f.base);atomic_init(&f.oversized,false);atomic_init(&f.delay_stamp,100);
    vr_resource_cache *c=vr_resource_cache_create_json(2U,clock_ms,owned_cb,&f);assert(c);
    vr_resource_json_snapshot *a=owned_get(c,&f,NULL),*b;
    assert(!strcmp(vr_resource_json_snapshot_body(a),"{\"sample\":1}"));
    set_time(&f.base,3099);b=owned_get(c,&f,NULL);assert(a==b);vr_resource_json_snapshot_release(b);
    set_time(&f.base,3100);b=owned_get(c,&f,NULL);assert(a!=b);vr_resource_json_snapshot_release(b);
    b=owned_get(c,&f,"");assert(!strcmp(vr_resource_json_snapshot_body(b),"{\"sample\":3}"));vr_resource_json_snapshot_release(b);
    atomic_store(&f.base.entered,0U);atomic_store(&f.base.full_block,true);
    vr_resource_cache_job *job=submit(c,"cancel",10000U),*queued;
    wait_enter(&f.base,2U);queued=submit(c,"queued",10000U);
    vr_resource_cache_state status;assert(!vr_resource_cache_submit(c,"busy",1000U,&status)&&status==VR_RESOURCE_BUSY);
    vr_resource_cache_cancel(job);assert(owned_wait(job,&f,&b)==VR_RESOURCE_CANCELLED&&!b);
    vr_resource_cache_cancel(queued);vr_resource_cache_job_free(queued);
    vr_resource_cache_job_free(job);atomic_store(&f.base.full_block,false);
    for(unsigned i=0;i<3000U;++i){
        job=vr_resource_cache_submit(c,"cancel",10000U,&status);if(job)break;sleep_ms(1);
    }
    assert(job&&owned_wait(job,&f,&b)==VR_RESOURCE_OK);
    assert(!strcmp(vr_resource_json_snapshot_body(b),"{\"sample\":5}"));
    vr_resource_cache_job_free(job);vr_resource_json_snapshot_release(b);
    atomic_store(&f.oversized,true);
    job=submit(c,"oversized",10000U);assert(owned_wait(job,&f,&b)==VR_RESOURCE_FAILED&&!b);vr_resource_cache_job_free(job);
    atomic_store(&f.oversized,false);atomic_store(&f.base.fail_full,true);
    job=submit(c,"failed",10000U);assert(owned_wait(job,&f,&b)==VR_RESOURCE_FAILED&&!b);vr_resource_cache_job_free(job);
    atomic_store(&f.base.fail_full,false);
    /* Timeout from a blocked sample must never cache its late value. */
    atomic_store(&f.base.entered,0U);atomic_store(&f.base.full_block,true);
    job=submit(c,"timeout",10U);wait_enter(&f.base,2U);set_time(&f.base,clock_ms(&f.base)+10);
    assert(owned_wait(job,&f,&b)==VR_RESOURCE_TIMEOUT&&!b);vr_resource_cache_job_free(job);
    atomic_store(&f.base.full_block,false);done(c);
    assert(!strcmp(vr_resource_json_snapshot_body(a),"{\"sample\":1}"));vr_resource_json_snapshot_release(a);
    puts("PASS owned JSON completed-at TTL, null/empty key, immutable refs after replacement/drain, cancellation/capacity/timeout/oversize/failure");
}
int main(int argc,char **argv){
    if(argc==2&&!strcmp(argv[1],"sequence"))return sequence();
    if(argc==2&&!strcmp(argv[1],"owned")){owned_test();return 0;}
    if(argc!=1)return 2;
    fixture f;reset(&f);
    vr_resource_cache *c=vr_resource_cache_create(8U,clock_ms,nv_cb,full_cb,&f);assert(c);
    /* Exact original TTLs, completion stamp, Option key distinction.
     * HTTP/WS are simply different callers of the same test manager. */
    vr_resource_snapshot_token a=get(c,&f,NULL);assert(a.token==1U&&a.nvidia.token==1U);counts(&f,1,1);
    set_time(&f,2999);assert(get(c,&f,NULL).token==1U);counts(&f,1,1);
    set_time(&f,3000);assert(get(c,&f,NULL).token==2U);counts(&f,2,1);
    set_time(&f,3001);assert(get(c,&f,"").token==3U);counts(&f,3,1);
    assert(get(c,&f,"").token==3U);assert(get(c,&f,NULL).token==4U);counts(&f,4,1);
    set_time(&f,9999);assert(get(c,&f,"D128").nvidia.token==1U);counts(&f,5,1);
    set_time(&f,10000);assert(get(c,&f,"D128").token==5U); /* full cache still fresh */
    assert(get(c,&f,"D129").nvidia.token==2U);counts(&f,6,2);
    atomic_store(&f.null_nv,true);set_time(&f,20000);assert(get(c,&f,"D129").nvidia.is_null);counts(&f,7,3);
    set_time(&f,20001);assert(get(c,&f,"D128").nvidia.is_null);counts(&f,8,3);
    /* Full error is not cached, independent NVIDIA completed remains. */
    set_time(&f,23002);atomic_store(&f.fail_full,true);
    vr_resource_cache_job *j=submit(c,"D128",10000U);
    assert(wait_job(j,&f,NULL)==VR_RESOURCE_FAILED);vr_resource_cache_job_free(j);counts(&f,9,3);
    atomic_store(&f.fail_full,false);assert(get(c,&f,"D128").token==10U);counts(&f,10,3);
    /* Fake monotonic rollback invalidates old entries conservatively. */
    set_time(&f,1);assert(get(c,&f,"D128").token==11U);counts(&f,11,4);
    done(c);
    /* Eight concurrent synthetic HTTP/WS callers share one serial sample. */
    reset(&f);c=vr_resource_cache_create(8U,clock_ms,nv_cb,full_cb,&f);assert(c);
    atomic_store(&f.full_block,true);
    pthread_t callers[8];client clients[8];atomic_uint ready=ATOMIC_VAR_INIT(0U);
    for(size_t i=0;i<8U;++i){clients[i]=(client){c,&f,&ready,{0}};assert(!pthread_create(&callers[i],NULL,concurrent_client,&clients[i]));}
    wait_enter(&f,2U);
    for(unsigned int i=0;i<3000U&&atomic_load(&ready)!=8U;++i)sleep_ms(1);
    assert(atomic_load(&ready)==8U);
    vr_resource_cache_state saturated;assert(!vr_resource_cache_submit(c,"extra",10000U,&saturated)&&saturated==VR_RESOURCE_BUSY);
    atomic_store(&f.full_block,false);
    for(size_t i=0;i<8U;++i){assert(!pthread_join(callers[i],NULL));assert(clients[i].value.token==1U&&clients[i].value.nvidia.token==1U);}
    counts(&f,1,1);done(c);
    /* A failed new device must not serve the other cached device. The
     * prior still-fresh A remains eligible for an A request, as Rust's
     * cache assignment only occurs on successful sample_uncached. */
    reset(&f);c=vr_resource_cache_create(2U,clock_ms,nv_cb,full_cb,&f);assert(c);
    assert(get(c,&f,"A").token==1U);set_time(&f,100);
    atomic_store(&f.fail_full,true);j=submit(c,"B",10000U);
    assert(wait_job(j,&f,NULL)==VR_RESOURCE_FAILED);vr_resource_cache_job_free(j);
    assert(get(c,&f,"A").token==1U);counts(&f,2,1);
    atomic_store(&f.fail_full,false);assert(get(c,&f,"B").token==3U);counts(&f,3,1);done(c);
    /* FIFO distinct key cannot be bypassed by same-key waiters. */
    reset(&f);c=vr_resource_cache_create(4U,clock_ms,nv_cb,full_cb,&f);assert(c);
    atomic_store(&f.full_block,true);vr_resource_cache_job *a1=submit(c,"A",10000U);wait_enter(&f,2U);
    vr_resource_cache_job *b=submit(c,"B",10000U),*a2=submit(c,"A",10000U),*a3=submit(c,"A",10000U);
    vr_resource_cache_state st;assert(!vr_resource_cache_submit(c,"C",10000U,&st)&&st==VR_RESOURCE_BUSY);
    set_time(&f,2000);atomic_store(&f.full_block,false);
    vr_resource_snapshot_token va,vb,va2,va3;
    assert(wait_job(a1,&f,&va)==VR_RESOURCE_OK&&wait_job(b,&f,&vb)==VR_RESOURCE_OK&&
           wait_job(a2,&f,&va2)==VR_RESOURCE_OK&&wait_job(a3,&f,&va3)==VR_RESOURCE_OK);
    assert(va.token==1U&&vb.token==2U&&va2.token==3U&&va3.token==3U);counts(&f,3,1);
    set_time(&f,4999);assert(get(c,&f,"A").token==3U); /* stamped after blocked completion */
    set_time(&f,5000);assert(get(c,&f,"A").token==4U);
    vr_resource_cache_job_free(a1);vr_resource_cache_job_free(b);vr_resource_cache_job_free(a2);vr_resource_cache_job_free(a3);
    done(c);
    /* Active cancellation/timeout holds actual slot while fixture blocked.
     * Cancelled queued waiter removed; later same key must resample. */
    reset(&f);c=vr_resource_cache_create(2U,clock_ms,nv_cb,full_cb,&f);assert(c);
    atomic_store(&f.full_block,true);a1=submit(c,"X",10000U);wait_enter(&f,2U);b=submit(c,"Y",10000U);
    vr_resource_cache_cancel(b);assert(vr_resource_cache_poll(b,0,NULL)==VR_RESOURCE_CANCELLED);
    a2=submit(c,"X",10000U); /* prunes abandoned queued Y */
    vr_resource_cache_cancel(a1);assert(vr_resource_cache_poll(a1,0,NULL)==VR_RESOURCE_CANCELLED);
    assert(!vr_resource_cache_submit(c,"Z",10000U,&st)&&st==VR_RESOURCE_BUSY);
    counts(&f,1,1);atomic_store(&f.full_block,false);
    assert(wait_job(a2,&f,&va2)==VR_RESOURCE_OK&&va2.token==2U);counts(&f,2,1);
    vr_resource_cache_job_free(a1);vr_resource_cache_job_free(a2);vr_resource_cache_job_free(b);done(c);
    reset(&f);c=vr_resource_cache_create(1U,clock_ms,nv_cb,full_cb,&f);assert(c);
    atomic_store(&f.nv_block,true);a1=submit(c,"X",10U);wait_enter(&f,1U);
    set_time(&f,10);assert(vr_resource_cache_poll(a1,10,NULL)==VR_RESOURCE_TIMEOUT);
    assert(!vr_resource_cache_submit(c,"X",10000U,&st)&&st==VR_RESOURCE_BUSY);counts(&f,0,1);
    atomic_store(&f.nv_block,false);
    vr_resource_cache_job_free(a1);
    for(unsigned int i=0;i<3000U;++i){a2=vr_resource_cache_submit(c,"X",10000U,&st);if(a2)break;assert(st==VR_RESOURCE_BUSY);sleep_ms(1);}
    assert(a2&&wait_job(a2,&f,&va2)==VR_RESOURCE_OK&&va2.nvidia.token==2U);counts(&f,1,2);
    vr_resource_cache_job_free(a2);done(c);
    /* A timed-out queued waiter is pruned; timed-out full callback must
     * not publish a snapshot, but already completed NVIDIA remains cached. */
    reset(&f);c=vr_resource_cache_create(2U,clock_ms,nv_cb,full_cb,&f);assert(c);
    atomic_store(&f.full_block,true);a1=submit(c,"X",10U);wait_enter(&f,2U);b=submit(c,"Y",5U);
    set_time(&f,10);assert(vr_resource_cache_poll(a1,10,NULL)==VR_RESOURCE_TIMEOUT);
    assert(vr_resource_cache_poll(b,10,NULL)==VR_RESOURCE_TIMEOUT);
    a2=submit(c,"X",10000U); /* queued expiry frees only queued slot */
    assert(!vr_resource_cache_submit(c,"Z",10000U,&st)&&st==VR_RESOURCE_BUSY);
    atomic_store(&f.full_block,false);
    assert(wait_job(a2,&f,&va2)==VR_RESOURCE_OK&&va2.token==2U&&va2.nvidia.token==1U);counts(&f,2,1);
    vr_resource_cache_job_free(a1);vr_resource_cache_job_free(a2);vr_resource_cache_job_free(b);done(c);
    /* Fixture failure (distinct from intentional native null) does not
     * manufacture a cache entry; subsequent retry probes again. */
    reset(&f);c=vr_resource_cache_create(2U,clock_ms,nv_cb,full_cb,&f);assert(c);
    atomic_store(&f.fail_nv,true);a1=submit(c,NULL,10000U);assert(wait_job(a1,&f,NULL)==VR_RESOURCE_FAILED);counts(&f,0,1);
    vr_resource_cache_job_free(a1);atomic_store(&f.fail_nv,false);
    assert(get(c,&f,NULL).nvidia.token==2U);counts(&f,1,2);done(c);
    /* Stop refuses unsafe destruction, marks handles, then drains.
     * Handles may be polled/freed after manager destroyed. */
    reset(&f);c=vr_resource_cache_create(2U,clock_ms,nv_cb,full_cb,&f);assert(c);
    atomic_store(&f.full_block,true);a1=submit(c,"X",10000U);wait_enter(&f,2U);b=submit(c,"Y",10000U);
    vr_resource_cache_stop(c);assert(vr_resource_cache_poll(a1,0,NULL)==VR_RESOURCE_STOPPED);
    assert(vr_resource_cache_poll(b,0,NULL)==VR_RESOURCE_STOPPED);
    assert(!vr_resource_cache_wait_stopped(c,20U)&&!vr_resource_cache_destroy(c));
    assert(!vr_resource_cache_submit(c,"Z",10000U,&st)&&st==VR_RESOURCE_STOPPED);
    atomic_store(&f.full_block,false);assert(vr_resource_cache_wait_stopped(c,3000U));assert(vr_resource_cache_destroy(c));
    assert(vr_resource_cache_poll(a1,0,NULL)==VR_RESOURCE_STOPPED&&vr_resource_cache_poll(b,0,NULL)==VR_RESOURCE_STOPPED);counts(&f,1,1);
    vr_resource_cache_job_free(a1);vr_resource_cache_job_free(b);
    puts("PASS synthetic resource TTL/key/FIFO/null/failure, cancellation/deadline/saturation, shutdown and lifetime");
    return 0;
}
