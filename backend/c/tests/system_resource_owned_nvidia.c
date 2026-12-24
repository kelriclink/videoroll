#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_cache.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    atomic_int_fast64_t now;
    atomic_uint nv_calls,full_calls,entered;
    atomic_bool nv_block,full_block,fail_nv,fail_full,null_nv,oversize;
} fixture;
static void sleep_ms(long ms){struct timespec t={.tv_sec=ms/1000L,.tv_nsec=ms%1000L*1000000L};(void)nanosleep(&t,NULL);}
static int64_t clock_ms(void *arg){return atomic_load(&((fixture*)arg)->now);}
static void reset(fixture *f){
    atomic_init(&f->now,0);atomic_init(&f->nv_calls,0);atomic_init(&f->full_calls,0);atomic_init(&f->entered,0);
    atomic_init(&f->nv_block,false);atomic_init(&f->full_block,false);atomic_init(&f->fail_nv,false);
    atomic_init(&f->fail_full,false);atomic_init(&f->null_nv,false);atomic_init(&f->oversize,false);
}
static bool nv(void *arg,int64_t deadline,const atomic_bool *cancelled,char **body){
    (void)deadline;(void)cancelled;fixture *f=arg;
    unsigned n=atomic_fetch_add(&f->nv_calls,1U)+1U;atomic_store(&f->entered,1U);
    while(atomic_load(&f->nv_block))sleep_ms(1);
    char raw[64];int written=snprintf(raw,sizeof(raw),"{\"probe\":%u}",n);
    assert(written>0&&(size_t)written<sizeof(raw));
    if(atomic_load(&f->oversize)){
        *body=malloc(65538U);assert(*body);memset(*body,' ',65537U);(*body)[65537U]=0;
    }else *body=strdup(atomic_load(&f->null_nv)?"null":raw);
    return *body&&!atomic_load(&f->fail_nv);
}
static bool full(void *arg,const char *key,int64_t deadline,const atomic_bool *cancelled,const char *json,char **body){
    (void)key;(void)deadline;(void)cancelled;fixture *f=arg;
    unsigned n=atomic_fetch_add(&f->full_calls,1U)+1U;atomic_store(&f->entered,2U);
    while(atomic_load(&f->full_block))sleep_ms(1);
    char raw[128];assert(json);
    int written=snprintf(raw,sizeof(raw),"{\"sample\":%u,\"nvidia\":%s}",n,json);
    assert(written>0&&(size_t)written<sizeof(raw));*body=strdup(raw);
    return *body&&!atomic_load(&f->fail_full);
}
static vr_resource_cache_job *submit(vr_resource_cache *c,const char *key,uint32_t timeout){
    vr_resource_cache_state state;vr_resource_cache_job *j=vr_resource_cache_submit(c,key,timeout,&state);
    assert(j&&state==VR_RESOURCE_PENDING);return j;
}
static vr_resource_cache_state wait_job(vr_resource_cache_job *j,fixture *f,vr_resource_json_snapshot **out){
    for(unsigned i=0;i<3000U;++i){
        vr_resource_cache_state s=vr_resource_cache_poll_json(j,clock_ms(f),out);
        if(s!=VR_RESOURCE_PENDING)return s;
        sleep_ms(1);
    }
    assert(!"test job did not finish");return VR_RESOURCE_FAILED;
}
static vr_resource_json_snapshot *get(vr_resource_cache *c,fixture *f,const char *key){
    vr_resource_cache_job *j=submit(c,key,10000U);vr_resource_json_snapshot *out=NULL;
    assert(wait_job(j,f,&out)==VR_RESOURCE_OK&&out);vr_resource_cache_job_free(j);return out;
}
static void expect(vr_resource_cache *c,fixture *f,const char *key,const char *expected){
    vr_resource_json_snapshot *v=get(c,f,key);assert(!strcmp(expected,vr_resource_json_snapshot_body(v)));
    vr_resource_json_snapshot_release(v);
}
static void wait_enter(fixture *f,unsigned which){
    for(unsigned i=0;i<3000U;++i){if(atomic_load(&f->entered)==which)return;sleep_ms(1);}
    assert(!"test callback did not enter");
}
static void done(vr_resource_cache *c){
    vr_resource_cache_stop(c);assert(vr_resource_cache_wait_stopped(c,3000U)&&vr_resource_cache_destroy(c));
}
static void counts(fixture *f,unsigned n,unsigned full_n){
    assert(atomic_load(&f->nv_calls)==n&&atomic_load(&f->full_calls)==full_n);
}
static int sequence(void){
    struct {int64_t now;const char *key;bool null_nv;} rows[]={
        {0,NULL,false},{2999,NULL,false},{3000,NULL,false},{3001,"",false},{3001,"",false},{3001,NULL,false},
        {9999,"D128",false},{10000,"D128",false},{10000,"D129",false},{20000,"D129",true},
        {20001,"D128",true},{23001,"D128",true},{23001,"D128",true},{29999,"X",false},{30000,"Y",false}};
    fixture f;reset(&f);
    vr_resource_cache *c=vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,full,&f);assert(c&&vr_resource_cache_is_json(c));
    for(size_t i=0;i<sizeof(rows)/sizeof(rows[0]);++i){
        atomic_store(&f.now,rows[i].now);atomic_store(&f.null_nv,rows[i].null_nv);
        vr_resource_json_snapshot *v=get(c,&f,rows[i].key);puts(vr_resource_json_snapshot_body(v));
        vr_resource_json_snapshot_release(v);
    }
    done(c);return 0;
}
int main(int argc,char **argv){
    if(argc==2&&!strcmp(argv[1],"sequence"))return sequence();
    assert(argc==1);fixture f;reset(&f);
    assert(!vr_resource_cache_create_json_nvidia(4U,clock_ms,NULL,full,&f));
    assert(!vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,NULL,&f));
    vr_resource_cache *c=vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,full,&f);assert(c);
    vr_resource_json_snapshot *held=get(c,&f,"A");counts(&f,1,1);
    atomic_store(&f.now,10000);atomic_store(&f.fail_full,true);
    vr_resource_cache_job *j=submit(c,"B",10000U);vr_resource_json_snapshot *out=NULL;
    assert(wait_job(j,&f,&out)==VR_RESOURCE_FAILED&&!out);vr_resource_cache_job_free(j);counts(&f,2,2);
    atomic_store(&f.fail_full,false);
    expect(c,&f,"B","{\"sample\":3,\"nvidia\":{\"probe\":2}}");counts(&f,2,3);
    atomic_store(&f.now,20000);atomic_store(&f.fail_nv,true);
    j=submit(c,"C",10000U);assert(wait_job(j,&f,&out)==VR_RESOURCE_FAILED&&!out);vr_resource_cache_job_free(j);counts(&f,3,3);
    atomic_store(&f.fail_nv,false);atomic_store(&f.oversize,true);
    j=submit(c,"C",10000U);assert(wait_job(j,&f,&out)==VR_RESOURCE_FAILED&&!out);vr_resource_cache_job_free(j);counts(&f,4,3);
    atomic_store(&f.oversize,false);atomic_store(&f.null_nv,true);
    expect(c,&f,"C","{\"sample\":4,\"nvidia\":null}");counts(&f,5,4);
    atomic_store(&f.null_nv,false);
    expect(c,&f,"D","{\"sample\":5,\"nvidia\":null}");counts(&f,5,5);
    done(c);assert(!strcmp(vr_resource_json_snapshot_body(held),"{\"sample\":1,\"nvidia\":{\"probe\":1}}"));
    vr_resource_json_snapshot_release(held);
    /* Stamp independent probe at completion, not start. */
    reset(&f);c=vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,full,&f);assert(c);
    atomic_store(&f.nv_block,true);
    j=submit(c,"A",10000U);wait_enter(&f,1U);atomic_store(&f.now,2000);atomic_store(&f.nv_block,false);
    assert(wait_job(j,&f,&out)==VR_RESOURCE_OK&&out);vr_resource_cache_job_free(j);vr_resource_json_snapshot_release(out);
    atomic_store(&f.now,11999);expect(c,&f,"B","{\"sample\":2,\"nvidia\":{\"probe\":1}}");
    atomic_store(&f.now,12000);expect(c,&f,"C","{\"sample\":3,\"nvidia\":{\"probe\":2}}");counts(&f,2,3);done(c);
    /* Cancellation before NVIDIA completion cannot publish it. */
    reset(&f);c=vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,full,&f);assert(c);
    atomic_store(&f.nv_block,true);j=submit(c,"A",10000U);wait_enter(&f,1U);vr_resource_cache_cancel(j);
    assert(wait_job(j,&f,&out)==VR_RESOURCE_CANCELLED&&!out);vr_resource_cache_job_free(j);
    atomic_store(&f.nv_block,false);
    expect(c,&f,"B","{\"sample\":1,\"nvidia\":{\"probe\":2}}");counts(&f,2,1);done(c);
    /* A completed NVIDIA remains cached when a later full job times out;
     * the queued retry builds a new independent full sample. */
    reset(&f);c=vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,full,&f);assert(c);
    atomic_store(&f.full_block,true);j=submit(c,"A",10U);wait_enter(&f,2U);
    atomic_store(&f.now,10);assert(wait_job(j,&f,&out)==VR_RESOURCE_TIMEOUT&&!out);vr_resource_cache_job_free(j);
    atomic_store(&f.full_block,false);
    expect(c,&f,"B","{\"sample\":2,\"nvidia\":{\"probe\":1}}");counts(&f,1,2);done(c);
    puts("PASS owned NVIDIA completion TTL/null/key-independent reuse, distinct internal failure/cap, retention, cancel and deadline");
    return 0;
}
