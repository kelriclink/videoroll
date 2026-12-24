#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_local_sampler.h"
#include "videoroll/system_resource_readiness.h"
#include "yyjson.h"
#include <stdlib.h>
#include <string.h>
#define PROFILE_CAP (1024U*1024U)
static int64_t clock_ms(void *ctx){(void)ctx;return vr_resource_local_monotonic_ms();}
static bool sample(void *arg,const char *key,int64_t deadline,const atomic_bool *cancelled,char **body){
    (void)key;vr_resource_local_sampler *s=arg;*body=NULL;
    vr_resource_local_snapshot snapshot;
    if(vr_resource_local_collect_kernel(s->proc,s->cgroup2,s->parallelism,deadline,cancelled,&snapshot)!=VR_LOCAL_COLLECT_OK)return false;
    bool okay=vr_resource_local_json(&snapshot.input,body);
    vr_resource_local_snapshot_clear(&snapshot);return okay;
}
vr_resource_cache *vr_resource_local_sampler_create(unsigned capacity,vr_resource_local_sampler *s){
    if(!s||!vr_resource_kernel_is_proc_root(s->proc)||
        (s->cgroup2&&!vr_resource_kernel_is_cgroup2_root(s->cgroup2)))return NULL;
    return vr_resource_cache_create_json(capacity,clock_ms,sample,s);
}
vr_resource_cache_job *vr_resource_local_sampler_submit(vr_resource_cache *cache,vr_resource_profile_read read_profile,
    void *arg,const unsigned char *env,size_t env_n,uint32_t timeout,vr_resource_cache_state *immediate){
    if(immediate)*immediate=VR_RESOURCE_FAILED;
    if(!vr_resource_cache_is_json(cache)||!read_profile||!timeout||timeout>10000U)return NULL;
    int64_t start=clock_ms(NULL);
    if(start<0||start>INT64_MAX-(int64_t)timeout)return NULL;
    char *profile=NULL,*key_json=NULL;
    bool ok=read_profile(arg,&profile);
    if(!ok||!profile){free(profile);return NULL;}
    size_t n=strnlen(profile,PROFILE_CAP+1U);
    ok=n<=PROFILE_CAP&&vr_resource_intel_key_project((const unsigned char*)profile,n,env,env_n,&key_json);
    free(profile);if(!ok)return NULL;
    yyjson_doc *doc=yyjson_read(key_json,strlen(key_json),0);free(key_json);
    if(!doc)return NULL;
    yyjson_val *v=yyjson_doc_get_root(doc);
    const char *key=yyjson_get_str(v);
    vr_resource_cache_job *job=NULL;
    int64_t now=clock_ms(NULL);
    if(now<start||now-start>=(int64_t)timeout){if(immediate)*immediate=VR_RESOURCE_TIMEOUT;}
    else if(yyjson_is_null(v)||(key&&strlen(key)==yyjson_get_len(v)))
        job=vr_resource_cache_submit(cache,key,timeout-(uint32_t)(now-start),immediate);
    yyjson_doc_free(doc);return job;
}
