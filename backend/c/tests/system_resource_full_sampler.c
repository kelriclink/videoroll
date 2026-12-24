#define _GNU_SOURCE
#include "videoroll/system_resource_full_sampler.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <linux/magic.h>
#include <time.h>
#include <unistd.h>

/* Actual guarded opens, never real read: static synthetic bytes, including
 * both CPU snapshots (Rust reports null on no delta). */
static const char *paths[]={"/proc/stat","/proc/stat","/proc/meminfo","/proc/loadavg"};
static const char *bytes[]={"cpu 10 1 3 80 6 0 0 0 2 0\n","cpu 10 1 3 80 6 0 0 0 2 0\n",
    "MemTotal: 8192 kB\nMemAvailable: 2048 kB\n","0.25 0.50 0.75 1/20 123\n"};
static size_t step,offset;
ssize_t __wrap_read(int fd,void *buf,size_t n){
    assert(step<4U&&n);
    char fdpath[64],path[256];
    int written=snprintf(fdpath,sizeof(fdpath),"/proc/self/fd/%d",fd);
    assert(written>0&&(size_t)written<sizeof(fdpath));
    ssize_t got=readlink(fdpath,path,sizeof(path)-1U);assert(got>=0);path[got]=0;
    struct stat st;struct statfs fs;
    assert(!strcmp(path,paths[step])&&!fstat(fd,&st)&&S_ISREG(st.st_mode)&&
        !fstatfs(fd,&fs)&&fs.f_type==(long)PROC_SUPER_MAGIC);
    size_t len=strlen(bytes[step])-offset;
    if(!len){++step;offset=0;return 0;}
    if(len>n)len=n;
    memcpy(buf,bytes[step]+offset,len);offset+=len;return (ssize_t)len;
}
static void different_ns(const char *path,const char *outside){
    char link[128];ssize_t n=readlink(path,link,sizeof(link)-1U);assert(n>0);link[n]=0;assert(strcmp(link,outside));
}
typedef struct {unsigned calls;bool enabled,fail;} profile_ctx;
static bool profile(void *arg,char **out){
    profile_ctx *f=arg;++f->calls;
    *out=strdup(f->enabled?"{\"use_intel_gpu\":true}":"{}");
    return *out&&!f->fail;
}
static vr_resource_cache_state wait_job(vr_resource_cache_job *job,vr_resource_json_snapshot **out){
    for(unsigned i=0;i<3000U;++i){
        vr_resource_cache_state state=vr_resource_cache_poll_json(job,vr_resource_local_monotonic_ms(),out);
        if(state!=VR_RESOURCE_PENDING)return state;
        struct timespec t={.tv_nsec=1000000L};(void)nanosleep(&t,NULL);
    }
    assert(!"job did not terminate");return VR_RESOURCE_FAILED;
}
int main(int argc,char **argv){
    assert(argc==3&&getpid()==1);
    different_ns("/proc/self/ns/mnt",argv[1]);different_ns("/proc/self/ns/pid",argv[2]);
    vr_resource_kernel_fd *proc=vr_resource_kernel_root_open(VR_RESOURCE_PROC_ROOT);assert(proc);
    static const unsigned char gpu[]="0, Synthetic V100, 32768, 8192, 24576, 57, 65, 111.2\n";
    static const unsigned char procs[]="1, 32\n2, 64\n3, 128\n42, 0\n";
    static const unsigned char readiness[]="{\"ready\":true,\"reason\":\"synthetic\",\"sampled_at_unix\":1000}";
    const vr_resource_role_specimen roles[]={
        {1U,(const unsigned char*)"synthetic CUDA_ASR",18U},
        {2U,(const unsigned char*)"synthetic demucs",16U},
        {3U,(const unsigned char*)"synthetic resident",18U}
    };
    const vr_resource_full_fixture f={
        .local={proc,NULL,8U},
        .supplemental={
            .sampled_at="2026-12-23T06:00:00+00:00",.nvidia_at="2026-12-23T06:00:00Z",
            .device_key="/dev/dri/renderD128",.intel_exists=true,.intel_vendor="0x8086",
            .intel_pci="0x1234",.intel_slot="0000:00:02.0",.intel_driver="i915",
            .pmu_json="[{\"name\":\"Render\",\"percent\":60},{\"name\":\"Video\",\"percent\":25.5}]",
            .gpu=gpu,.gpu_len=sizeof(gpu)-1U,.procs=procs,.procs_len=sizeof(procs)-1U,
            .readiness=readiness,.readiness_len=sizeof(readiness)-1U,.now=1000,
            .roles=roles,.role_count=sizeof(roles)/sizeof(roles[0])
        },
        .df_root="Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 1024 512 500 51% /\n",
        .df_media="Filesystem 1024-blocks Used Available Capacity Mounted on\nsynthetic 4096 1000 3000 25% /synthetic media\n",
        .media_path="/synthetic media;not-a-shell"
    };
    vr_resource_cache *cache=vr_resource_full_fixture_create(4U,&f);assert(cache);
    profile_ctx p={0};vr_resource_cache_state state;
    vr_resource_cache_job *a=vr_resource_local_sampler_submit(cache,profile,&p,NULL,0U,2000U,&state);assert(a);
    vr_resource_cache_job *b=vr_resource_local_sampler_submit(cache,profile,&p,NULL,0U,2000U,&state);assert(b);
    vr_resource_json_snapshot *first=NULL,*second=NULL;
    assert(wait_job(a,&first)==VR_RESOURCE_OK&&first&&wait_job(b,&second)==VR_RESOURCE_OK&&first==second);
    assert(step==4U&&p.calls==2U);
    vr_resource_cache_job_free(a);vr_resource_cache_job_free(b);vr_resource_json_snapshot_release(second);
    p.fail=true;assert(!vr_resource_local_sampler_submit(cache,profile,&p,NULL,0U,2000U,&state)&&state==VR_RESOURCE_FAILED);
    assert(p.calls==3U);p.fail=false;p.enabled=true;
    step=offset=0U;
    a=vr_resource_local_sampler_submit(cache,profile,&p,NULL,0U,2000U,&state);assert(a);
    second=NULL;assert(wait_job(a,&second)==VR_RESOURCE_OK&&second&&second!=first&&step==4U);
    vr_resource_cache_job_free(a);
    /* Other device must never borrow matched synthetic metadata or sample. */
    static const unsigned char other[]="/dev/dri/renderD129";
    a=vr_resource_local_sampler_submit(cache,profile,&p,other,sizeof(other)-1U,2000U,&state);assert(a);
    vr_resource_json_snapshot *bad=NULL;
    assert(wait_job(a,&bad)==VR_RESOURCE_FAILED&&!bad&&step==4U);
    vr_resource_cache_job_free(a);
    /* Failure cannot replace last valid cache. */
    a=vr_resource_local_sampler_submit(cache,profile,&p,NULL,0U,2000U,&state);assert(a);
    assert(wait_job(a,&bad)==VR_RESOURCE_OK&&bad==second&&step==4U);
    vr_resource_cache_job_free(a);vr_resource_json_snapshot_release(bad);
    /* A changed key with 10ms budget cannot finish the 50ms CPU delay. */
    p.enabled=false;step=offset=0U;
    a=vr_resource_local_sampler_submit(cache,profile,&p,NULL,0U,10U,&state);assert(a);
    bad=NULL;assert(wait_job(a,&bad)==VR_RESOURCE_TIMEOUT&&!bad);
    vr_resource_cache_job_free(a);
    vr_resource_cache_stop(cache);assert(vr_resource_cache_wait_stopped(cache,3000U));assert(vr_resource_cache_destroy(cache));
    /* Cold job cancellation cannot publish. Stop/drain before touching
     * the wrapped-read fixture counters again. */
    step=offset=0U;
    cache=vr_resource_full_fixture_create(1U,&f);assert(cache);
    a=vr_resource_local_sampler_submit(cache,profile,&p,NULL,0U,2000U,&state);assert(a);
    vr_resource_cache_cancel(a);
    bad=NULL;assert(wait_job(a,&bad)==VR_RESOURCE_CANCELLED&&!bad);
    vr_resource_cache_job_free(a);
    vr_resource_cache_stop(cache);assert(vr_resource_cache_wait_stopped(cache,3000U));assert(vr_resource_cache_destroy(cache));
    /* Held outputs survive worker/cache drain. */
    printf("FULL N %s\nFULL V/dev/dri/renderD128 %s\n",
        vr_resource_json_snapshot_body(first),vr_resource_json_snapshot_body(second));
    vr_resource_json_snapshot_release(first);vr_resource_json_snapshot_release(second);
    vr_resource_kernel_close(proc);
    puts("PASS owned full fixture shared/key-held/failure-held/timeout/cancel and retained refs");
    return 0;
}
