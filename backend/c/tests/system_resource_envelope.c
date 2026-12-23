#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_envelope.h"
#include "videoroll/system_resource_probe.h"
#include "videoroll/system_resource_cache.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#define CAP (512U*1024U+1U)
typedef struct {unsigned char *p;size_t n;} bytes;
static bytes file(int fd,const char *name,size_t cap){
    bytes b={0};int f=openat(fd,name,O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
    if(f<0)return b;
    struct stat st;if(fstat(f,&st)||!S_ISREG(st.st_mode)){close(f);return b;}
    b.p=malloc(cap+1U);if(!b.p){close(f);return b;}
    while(b.n<cap){ssize_t n=read(f,b.p+b.n,cap-b.n);if(n<0&&errno==EINTR)continue;if(n<0){free(b.p);b=(bytes){0};break;}if(!n)break;b.n+=(size_t)n;}
    close(f);if(b.p)b.p[b.n]=0;return b;
}
static const char *text(bytes b){return b.p&&!memchr(b.p,0,b.n)?(const char*)b.p:NULL;}
static void trim(bytes *b){
    if(!b->p)return;
    int32_t a=0,z=(int32_t)b->n;
    while(a<z){int32_t i=a;UChar32 cp;U8_NEXT(b->p,i,z,cp);if(cp<0||!u_isUWhiteSpace(cp))break;a=i;}
    while(a<z){int32_t i=z;UChar32 cp;U8_PREV(b->p,a,i,cp);if(cp<0||!u_isUWhiteSpace(cp))break;z=i;}
    memmove(b->p,b->p+a,(size_t)(z-a));b->n=(size_t)(z-a);b->p[b->n]=0;
}
static bytes command(const char *bin,const char *ns,vr_resource_probe_kind kind,const char *path,const atomic_bool *cancel){
    char *raw=NULL;size_t length=0;
    if(vr_resource_probe_test_run(bin,ns,kind,path,cancel,&raw,&length)!=VR_PROBE_OK)return (bytes){0};
    return (bytes){(unsigned char*)raw,length};
}
typedef struct {
    const char *bin,*ns;atomic_int_fast64_t now;
    vr_resource_envelope_input in;vr_resource_local_input local;
    bytes files[17],gpu,procs;
    char *snapshots[3];
    unsigned int nv_calls,full_calls;
} fixture;
static int64_t clock_ms(void *arg){return atomic_load(&((fixture*)arg)->now);}
static bool nv_collect(void *arg,const atomic_bool *cancel,vr_resource_nvidia_token *out){
    fixture *f=arg;free(f->gpu.p);free(f->procs.p);
    f->gpu=command(f->bin,f->ns,VR_PROBE_NVIDIA_GPU,NULL,cancel);
    f->procs=command(f->bin,f->ns,VR_PROBE_NVIDIA_PROCESSES,NULL,cancel);
    ++f->nv_calls;*out=(vr_resource_nvidia_token){!f->gpu.p,f->nv_calls};return true;
}
static bool full_collect(void *arg,const char *device,const atomic_bool *cancel,vr_resource_nvidia_token nv,uint64_t *out){
    fixture *f=arg;
    if(f->full_calls>=3U)return false;
    bytes root=command(f->bin,f->ns,VR_PROBE_DF,"/",cancel),media=command(f->bin,f->ns,VR_PROBE_DF,f->local.media_path,cancel);
    f->local.df_root=text(root);f->local.df_media=text(media);
    f->in.device_key=device;f->in.gpu=nv.is_null?NULL:f->gpu.p;f->in.gpu_len=f->gpu.n;
    f->in.procs=f->procs.p;f->in.procs_len=f->procs.n;
    bool ok=vr_resource_envelope_project(&f->in,&f->snapshots[f->full_calls]);
    free(root.p);free(media.p);f->local.df_root=NULL;f->local.df_media=NULL;
    if(ok)*out=++f->full_calls;
    return ok;
}
static vr_resource_snapshot_token get(vr_resource_cache *c,fixture *f,const char *key){
    vr_resource_cache_state st;vr_resource_cache_job *job=vr_resource_cache_submit(c,key,10000U,&st);assert(job&&st==VR_RESOURCE_PENDING);
    vr_resource_snapshot_token result={0};
    for(unsigned int i=0;i<5000U;++i){
        st=vr_resource_cache_poll(job,clock_ms(f),&result);
        if(st!=VR_RESOURCE_PENDING)break;
        struct timespec delay={.tv_nsec=1000000L};(void)nanosleep(&delay,NULL);
    }
    assert(st==VR_RESOURCE_OK);vr_resource_cache_job_free(job);return result;
}
int main(int argc,char **argv){
    if(argc!=6||strncmp(argv[1],"/tmp/vr-resource-probe-envelope-",32U))return 2;
    fixture f={0};f.bin=argv[2];f.ns=argv[3];atomic_init(&f.now,0);
    const char *key=strcmp(argv[4],"N")?argv[4]+1:NULL;
    uint64_t cores=strtoull(argv[5],NULL,10);
    int dir=open(argv[1],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(dir<0)return 2;
    bytes marker=file(dir,".vr_envelope_fixture",32U);
    if(!marker.p||marker.n!=14U||memcmp(marker.p,"synthetic-only",14U)){free(marker.p);close(dir);return 2;}
    free(marker.p);
    const char *names[]={"cpu_start","meminfo","loadavg","memory.max","memory.current","memory.limit","memory.usage",
        "cpu.max","cpu.quota","cpu.period","vendor","pci","slot","driver","pmu","readiness","exists"};
    for(size_t i=0;i<17U;++i)f.files[i]=file(dir,names[i],i==15U?4097U:CAP);
    close(dir);
    for(size_t i=10;i<=13U;++i)trim(&f.files[i]);
    // Static CPU sample in both oracle and fixture => no invented utilization.
    f.local=(vr_resource_local_input){text(f.files[0]),text(f.files[0]),text(f.files[1]),text(f.files[2]),
        text(f.files[3]),text(f.files[4]),text(f.files[5]),text(f.files[6]),text(f.files[7]),text(f.files[8]),text(f.files[9]),
        NULL,NULL,"/synthetic media;not-a-shell",cores};
    static const unsigned char r1[]="synthetic CUDA_ASR",r2[]="synthetic demucs",r3[]="synthetic resident";
    const vr_resource_role_specimen roles[]={{1,r1,sizeof(r1)-1U},{2,r2,sizeof(r2)-1U},{3,r3,sizeof(r3)-1U}};
    f.in=(vr_resource_envelope_input){.local=&f.local,.sampled_at="2026-12-23T06:00:00+00:00",.nvidia_at="2026-12-23T06:00:00Z",
        .intel_exists=f.files[16].p!=NULL,.intel_vendor=text(f.files[10]),.intel_pci=text(f.files[11]),.intel_slot=text(f.files[12]),.intel_driver=text(f.files[13]),
        .pmu=f.files[14].p,.pmu_len=f.files[14].n,.readiness=f.files[15].p,.readiness_len=f.files[15].n,.roles=roles,.role_count=3U,.now=1000};
    vr_resource_cache *cache=vr_resource_cache_create(4U,clock_ms,nv_collect,full_collect,&f);assert(cache);
    vr_resource_snapshot_token http=get(cache,&f,key);atomic_store(&f.now,2999);
    vr_resource_snapshot_token ws=get(cache,&f,key);
    assert(http.token==1U&&ws.token==http.token&&http.nvidia.token==ws.nvidia.token&&f.full_calls==1U&&f.nv_calls==1U);
    char *event=NULL;assert(vr_resource_envelope_event(f.snapshots[ws.token-1U],"00000000-0000-4000-8000-000000000001",&event));
    printf("{\"http\":%s,\"event\":%s}",f.snapshots[http.token-1U],event);
    free(event);vr_resource_cache_stop(cache);assert(vr_resource_cache_wait_stopped(cache,3000U));assert(vr_resource_cache_destroy(cache));
    for(size_t i=0;i<17U;++i)free(f.files[i].p);
    for(size_t i=0;i<3U;++i)free(f.snapshots[i]);
    free(f.gpu.p);free(f.procs.p);return 0;
}
