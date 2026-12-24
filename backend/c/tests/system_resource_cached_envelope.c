#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_envelope.h"
#include "videoroll/system_resource_cache.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    atomic_int_fast64_t now;
    atomic_uint nv_calls,full_calls;
    atomic_bool unavailable,fail_full;
} fixture;
static const vr_resource_local_input local={
    .cpu_start="cpu 10 0 10 80 0 0 0 0 0 0\n",
    .cpu_end="cpu 40 0 30 130 0 0 0 0 0 0\n",
    .meminfo="MemTotal: 1024 kB\nMemAvailable: 512 kB\n",
    .loadavg="0.25 1.25 2.5 1/2 3\n",
    .mem_v2_max="1048576",.mem_v2_current="524288",
    .df_root="Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 1024 512 500 51% /\n",
    .media_path="/synthetic media",.parallelism=8U
};
static const unsigned char procs[]="1, 32\n2, 64\n";
static const unsigned char role[]="synthetic CUDA_ASR";
static const vr_resource_role_specimen roles[]={{1U,role,sizeof(role)-1U}};
static const unsigned char ready[]="{\"ready\":true,\"sampled_at_unix\":1000}";
static int64_t clock_ms(void *arg){return atomic_load(&((fixture*)arg)->now);}
static void reset(fixture *f){
    atomic_init(&f->now,0);atomic_init(&f->nv_calls,0);atomic_init(&f->full_calls,0);
    atomic_init(&f->unavailable,false);atomic_init(&f->fail_full,false);
}
static bool nv(void *arg,int64_t deadline,const atomic_bool *cancelled,char **out){
    fixture *f=arg;*out=NULL;
    if(clock_ms(f)>=deadline||(cancelled&&atomic_load(cancelled)))return false;
    unsigned n=atomic_fetch_add(&f->nv_calls,1U)+1U;
    char stamp[64],gpu[160];
    int a=snprintf(stamp,sizeof(stamp),"2026-12-24T00:%02u:00Z",n);
    int b=snprintf(gpu,sizeof(gpu),"0, Synthetic GPU %u, 32768, %u, 24576, 57, 65, 111.2\n",n,n);
    assert(a>0&&(size_t)a<sizeof(stamp)&&b>0&&(size_t)b<sizeof(gpu));
    vr_resource_envelope_input in={
        .nvidia_at=stamp,.gpu=atomic_load(&f->unavailable)?NULL:(const unsigned char*)gpu,.gpu_len=(size_t)b,
        .procs=procs,.procs_len=sizeof(procs)-1U,.roles=roles,.role_count=1U
    };
    return vr_resource_nvidia_envelope_project(&in,out);
}
static bool full(void *arg,const char *key,int64_t deadline,const atomic_bool *cancelled,const char *nvidia,char **out){
    fixture *f=arg;*out=NULL;
    if(clock_ms(f)>=deadline||(cancelled&&atomic_load(cancelled)))return false;
    unsigned n=atomic_fetch_add(&f->full_calls,1U)+1U;
    if(atomic_load(&f->fail_full))return false;
    char stamp[64];int a=snprintf(stamp,sizeof(stamp),"2026-12-24T00:%02u:00+00:00",n);
    assert(a>0&&(size_t)a<sizeof(stamp));
    vr_resource_envelope_input in={
        .local=&local,.sampled_at=stamp,.device_key=key,.readiness=ready,.readiness_len=sizeof(ready)-1U,.now=1000
    };
    /* No raw GPU/proc or nvidia_at available during full composition. */
    return vr_resource_envelope_project_cached_nvidia(&in,nvidia,out);
}
static vr_resource_cache_job *submit(vr_resource_cache *c,const char *key){
    vr_resource_cache_state state;vr_resource_cache_job *j=vr_resource_cache_submit(c,key,10000U,&state);
    assert(j&&state==VR_RESOURCE_PENDING);return j;
}
static vr_resource_cache_state wait_job(vr_resource_cache_job *j,fixture *f,vr_resource_json_snapshot **out){
    for(unsigned i=0;i<3000U;++i){
        vr_resource_cache_state s=vr_resource_cache_poll_json(j,clock_ms(f),out);
        if(s!=VR_RESOURCE_PENDING)return s;
        struct timespec t={.tv_nsec=1000000L};(void)nanosleep(&t,NULL);
    }
    assert(!"test job did not complete");return VR_RESOURCE_FAILED;
}
static vr_resource_json_snapshot *get(vr_resource_cache *c,fixture *f,const char *key){
    vr_resource_cache_job *j=submit(c,key);vr_resource_json_snapshot *out=NULL;
    assert(wait_job(j,f,&out)==VR_RESOURCE_OK&&out);vr_resource_cache_job_free(j);return out;
}
static void done(vr_resource_cache *c){
    vr_resource_cache_stop(c);assert(vr_resource_cache_wait_stopped(c,3000U)&&vr_resource_cache_destroy(c));
}
static void guards(void){
    static const unsigned char gpu[]="0, Synthetic GPU, 100, 12, 88, 0, 0, 0\n";
    vr_resource_envelope_input in={.local=&local,.sampled_at="2026-12-24T00:00:00+00:00",
        .nvidia_at="2026-12-24T00:00:00Z",.gpu=gpu,.gpu_len=sizeof(gpu)-1U,
        .procs=procs,.procs_len=sizeof(procs)-1U,.roles=roles,.role_count=1U,.device_key="/dev/dri/renderD128",
        .readiness=ready,.readiness_len=sizeof(ready)-1U,.now=1000};
    char *old=NULL,*cached=NULL,*fragment=NULL;
    assert(vr_resource_envelope_project(&in,&old)&&vr_resource_nvidia_envelope_project(&in,&fragment));
    in.gpu=NULL;in.gpu_len=0;in.procs=NULL;in.procs_len=0;in.nvidia_at=NULL;
    assert(vr_resource_envelope_project_cached_nvidia(&in,fragment,&cached)&&!strcmp(old,cached));
    free(old);free(cached);free(fragment);
    const char *bad[]={"[]","{}","null trailing",
        "{\"sampled_at\":\"x\",\"devices\":[],\"processes\":[],\"raw\":\"extra\"}",
        "{\"sampled_at\":\"x\",\"devices\":[],\"processes\":[{\"pid\":1,\"used_mib\":2,\"role\":\"unqualified\"}]}",
        "{\"sampled_at\":\"x\",\"devices\":[{\"index\":0,\"name\":\"bad\",\"total_mib\":-1,\"used_mib\":0,"
        "\"free_mib\":1,\"percent\":0,\"temperature_c\":0,\"power_w\":0}],\"processes\":[]}","{\"sampled_at\":\"x\",\"devices\":{},\"processes\":[]}"};
    for(size_t i=0;i<sizeof(bad)/sizeof(bad[0]);++i){cached=NULL;assert(!vr_resource_envelope_project_cached_nvidia(&in,bad[i],&cached)&&!cached);}
    assert(vr_resource_envelope_project_cached_nvidia(&in,"null",&cached));free(cached);
    fixture f;reset(&f);
    vr_resource_cache *c=vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,full,&f);assert(c);
    vr_resource_json_snapshot *held=get(c,&f,NULL);
    assert(atomic_load(&f.nv_calls)==1U);
    atomic_store(&f.now,10000);atomic_store(&f.fail_full,true);
    vr_resource_cache_job *j=submit(c,"D128");vr_resource_json_snapshot *result=NULL;
    assert(wait_job(j,&f,&result)==VR_RESOURCE_FAILED&&!result);
    vr_resource_cache_job_free(j);assert(atomic_load(&f.nv_calls)==2U);
    atomic_store(&f.fail_full,false);
    result=get(c,&f,"D129");assert(atomic_load(&f.nv_calls)==2U);
    done(c);
    assert(strstr(vr_resource_json_snapshot_body(held),"Synthetic GPU 1")&&
        strstr(vr_resource_json_snapshot_body(result),"Synthetic GPU 2"));
    assert(strstr(vr_resource_json_snapshot_body(held),"2026-12-24T00:01:00Z")&&
        strstr(vr_resource_json_snapshot_body(result),"2026-12-24T00:02:00Z"));
    vr_resource_json_snapshot_release(held);vr_resource_json_snapshot_release(result);
    puts("PASS cached NVIDIA public fragment shape, unchanged old projection, independent failure/retained references");
}
int main(int argc,char **argv){
    if(argc==1){guards();return 0;}
    if(argc!=2||strcmp(argv[1],"sequence"))return 2;
    struct {int64_t now;const char *key;bool unavailable;} ticks[]={
        {0,NULL,false},{2999,NULL,false},{3000,NULL,false},{3001,"",false},{3001,"",false},{3001,NULL,false},
        {9999,"D128",false},{10000,"D128",false},{10000,"D129",false},{20000,"D129",true},
        {20001,"D128",true},{23001,"D128",true},{23001,"D128",true},{29999,"X",false},{30000,"Y",false}};
    fixture f;reset(&f);
    vr_resource_cache *c=vr_resource_cache_create_json_nvidia(4U,clock_ms,nv,full,&f);assert(c);
    for(size_t i=0;i<sizeof(ticks)/sizeof(ticks[0]);++i){
        atomic_store(&f.now,ticks[i].now);atomic_store(&f.unavailable,ticks[i].unavailable);
        vr_resource_json_snapshot *v=get(c,&f,ticks[i].key);puts(vr_resource_json_snapshot_body(v));
        vr_resource_json_snapshot_release(v);
    }
    done(c);return 0;
}
