#define _POSIX_C_SOURCE 200809L
#include "system_resource_fixture.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static vr_resource_snapshot_token get(vr_resource_cache *cache,vr_resource_test_fixture *f,const char *key){
    vr_resource_cache_state st;vr_resource_cache_job *job=vr_resource_cache_submit(cache,key,10000U,&st);assert(job&&st==VR_RESOURCE_PENDING);
    vr_resource_snapshot_token result={0};
    for(unsigned int i=0;i<5000U;++i){
        st=vr_resource_cache_poll(job,vr_resource_test_fixture_clock(f),&result);
        if(st!=VR_RESOURCE_PENDING)break;
        struct timespec delay={.tv_nsec=1000000L};(void)nanosleep(&delay,NULL);
    }
    assert(st==VR_RESOURCE_OK);vr_resource_cache_job_free(job);return result;
}
int main(int argc,char **argv){
    if(argc!=6)return 2;
    const char *key=strcmp(argv[4],"N")?argv[4]+1:NULL;
    vr_resource_test_fixture *f=vr_resource_test_fixture_new(argv[1],argv[2],argv[3],strtoull(argv[5],NULL,10),false);
    if(!f)return 2;
    vr_resource_cache *cache=vr_resource_test_fixture_cache(f,4U);assert(cache);
    vr_resource_snapshot_token http=get(cache,f,key);vr_resource_test_fixture_set_time(f,2999);
    vr_resource_snapshot_token ws=get(cache,f,key);
    unsigned int full,nv;vr_resource_test_fixture_counts(f,&full,&nv);
    assert(http.token==1U&&ws.token==http.token&&http.nvidia.token==ws.nvidia.token&&full==1U&&nv==1U);
    char *event=NULL;assert(vr_resource_envelope_event(vr_resource_test_fixture_body(f,ws.token),"00000000-0000-4000-8000-000000000001",&event));
    printf("{\"http\":%s,\"event\":%s}",vr_resource_test_fixture_body(f,http.token),event);
    free(event);vr_resource_cache_stop(cache);assert(vr_resource_cache_wait_stopped(cache,3000U));assert(vr_resource_cache_destroy(cache));
    vr_resource_test_fixture_free(f);return 0;
}
