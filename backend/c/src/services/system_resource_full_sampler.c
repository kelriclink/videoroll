#include "videoroll/system_resource_full_sampler.h"
#include <string.h>

static int64_t clock_ms(void *ctx){(void)ctx;return vr_resource_local_monotonic_ms();}
static bool live(int64_t deadline,const atomic_bool *cancelled){
    int64_t now=clock_ms(NULL);
    return now>=0&&now<deadline&&(!cancelled||!atomic_load(cancelled));
}
static bool sample(void *arg,const char *key,int64_t deadline,const atomic_bool *cancelled,char **body){
    const vr_resource_full_fixture *f=arg;
    *body=NULL;
    /* Do not reuse one device's synthetic metadata for another key. */
    if(key&&(!f->supplemental.device_key||strcmp(key,f->supplemental.device_key)))return false;
    vr_resource_local_snapshot snapshot;
    if(vr_resource_local_collect_kernel(f->local.proc,f->local.cgroup2,f->local.parallelism,
        deadline,cancelled,&snapshot)!=VR_LOCAL_COLLECT_OK)return false;
    snapshot.input.df_root=f->df_root;
    snapshot.input.df_media=f->df_media;
    snapshot.input.media_path=f->media_path;
    vr_resource_envelope_input in=f->supplemental;
    in.local=&snapshot.input;
    in.device_key=key; /* absent profile means Intel null */
    bool okay=live(deadline,cancelled)&&
        vr_resource_envelope_project(&in,body);
    vr_resource_local_snapshot_clear(&snapshot);
    /* Cache owns/free body even when cancellation wins after projection. */
    return okay&&live(deadline,cancelled);
}
vr_resource_cache *vr_resource_full_fixture_create(unsigned capacity,const vr_resource_full_fixture *f){
    if(!f||f->supplemental.local||!f->supplemental.sampled_at||!f->supplemental.nvidia_at||
        !vr_resource_kernel_is_proc_root(f->local.proc)||
        (f->local.cgroup2&&!vr_resource_kernel_is_cgroup2_root(f->local.cgroup2)))return NULL;
    return vr_resource_cache_create_json(capacity,clock_ms,sample,(void*)f);
}
