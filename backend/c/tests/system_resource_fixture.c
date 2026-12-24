#define _POSIX_C_SOURCE 200809L
#include "system_resource_fixture.h"
#include "videoroll/system_resource_local_collect.h"
#include "videoroll/system_resource_parallelism.h"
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
struct vr_resource_test_fixture {
    const char *bin,*ns;atomic_int_fast64_t now;bool real_clock;int proc,cg,proc_self;
    vr_resource_envelope_input in;vr_resource_local_input local;
    bytes files[6],gpu,procs;
    char *snapshots[3];
    unsigned int nv_calls,full_calls;
};
typedef struct vr_resource_test_fixture fixture;
int64_t vr_resource_test_fixture_clock(void *arg){
    fixture *f=arg;if(!f->real_clock)return atomic_load(&f->now);
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000L;
}
void vr_resource_test_fixture_set_time(vr_resource_test_fixture *f,int64_t now){atomic_store(&f->now,now);}
static bool nv_collect(void *arg,const atomic_bool *cancel,vr_resource_nvidia_token *out){
    fixture *f=arg;free(f->gpu.p);free(f->procs.p);
    f->gpu=command(f->bin,f->ns,VR_PROBE_NVIDIA_GPU,NULL,cancel);
    f->procs=command(f->bin,f->ns,VR_PROBE_NVIDIA_PROCESSES,NULL,cancel);
    ++f->nv_calls;*out=(vr_resource_nvidia_token){!f->gpu.p,f->nv_calls};return true;
}
static bool full_collect(void *arg,const char *device,const atomic_bool *cancel,vr_resource_nvidia_token nv,uint64_t *out){
    fixture *f=arg;
    if(f->full_calls>=3U)return false;
    /* Trusted private synthetic directory FDs, native bounded collector;
     * no host path acquisition or LWS event-loop blocking. */
    int64_t now=vr_resource_local_monotonic_ms();
    if(now<0||now>INT64_MAX-10000LL)return false;
    vr_resource_local_snapshot snapshot;
    uint64_t cores=vr_resource_parallelism_estimate(f->proc_self,f->cg,NULL,0U);
    if(vr_resource_local_collect(f->proc,f->cg,cores,now+10000LL,cancel,&snapshot)!=VR_LOCAL_COLLECT_OK)return false;
    f->local=snapshot.input;f->local.media_path="/synthetic media;not-a-shell";
    bytes root=command(f->bin,f->ns,VR_PROBE_DF,"/",cancel),media=command(f->bin,f->ns,VR_PROBE_DF,f->local.media_path,cancel);
    f->local.df_root=text(root);f->local.df_media=text(media);
    f->in.device_key=device;f->in.gpu=nv.is_null?NULL:f->gpu.p;f->in.gpu_len=f->gpu.n;
    f->in.procs=f->procs.p;f->in.procs_len=f->procs.n;
    /* Only a detected Intel metadata specimen reaches the trusted fake
     * executable. Device path admission occurs again before spawn. */
    char *pmu_json=NULL;
    if(device&&f->in.intel_exists&&f->in.intel_vendor&&!strcmp(f->in.intel_vendor,"0x8086"))
        (void)vr_resource_pmu_test_sample(f->bin,f->ns,device,cancel,&pmu_json);
    f->in.pmu_json=pmu_json;
    bool ok=vr_resource_envelope_project(&f->in,&f->snapshots[f->full_calls]);
    free(pmu_json);f->in.pmu_json=NULL;
    free(root.p);free(media.p);
    vr_resource_local_snapshot_clear(&snapshot);
    f->local=(vr_resource_local_input){.media_path="/synthetic media;not-a-shell",.parallelism=cores};
    if(ok)*out=++f->full_calls;
    return ok;
}

vr_resource_test_fixture *vr_resource_test_fixture_new(const char *root,const char *bin,const char *ns,bool real_clock){
    if(!root||strncmp(root,"/tmp/vr-resource-probe-envelope-",32U)||!bin||!ns)return NULL;
    char current[128];ssize_t n=readlink("/proc/self/ns/mnt",current,sizeof(current)-1U);
    if(n<=0)return NULL;
    current[n]=0;if(strcmp(current,ns))return NULL;
    int dir=open(root,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(dir<0)return NULL;
    bytes marker=file(dir,".vr_envelope_fixture",32U);
    if(!marker.p||marker.n!=14U||memcmp(marker.p,"synthetic-only",14U)){free(marker.p);close(dir);return NULL;}
    free(marker.p);
    int cg=open("/sys/fs/cgroup",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(cg<0){close(dir);return NULL;}
    marker=file(cg,".vr_envelope_mount",32U);
    if(!marker.p||marker.n!=14U||memcmp(marker.p,"synthetic-only",14U)){free(marker.p);close(cg);close(dir);return NULL;}
    free(marker.p);
    int proc=open("/proc",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(proc<0){close(cg);close(dir);return NULL;}
    /* Refuse real proc/self (symlink) and any unmarked fixture directory. */
    int self=openat(proc,"self",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    marker=self>=0?file(self,".vr_parallelism_fixture",32U):(bytes){0};
    if(!marker.p||marker.n!=14U||memcmp(marker.p,"synthetic-only",14U)){
        free(marker.p);if(self>=0)close(self);close(proc);close(cg);close(dir);return NULL;
    }
    free(marker.p);
    fixture *f=calloc(1,sizeof(*f));
    if(!f){close(self);close(proc);close(cg);close(dir);return NULL;}
    f->bin=bin;f->ns=ns;f->proc=proc;f->cg=cg;f->proc_self=self;f->real_clock=real_clock;atomic_init(&f->now,0);
    static const char *names[]={"vendor","pci","slot","driver","readiness","exists"};
    for(size_t i=0;i<6U;++i)f->files[i]=file(dir,names[i],i==4U?4097U:CAP);
    close(dir);for(size_t i=0;i<4U;++i)trim(&f->files[i]);
    f->local=(vr_resource_local_input){.media_path="/synthetic media;not-a-shell"};
    static const unsigned char r1[]="synthetic CUDA_ASR",r2[]="synthetic demucs",r3[]="synthetic resident";
    static const vr_resource_role_specimen roles[]={{1,r1,sizeof(r1)-1U},{2,r2,sizeof(r2)-1U},{3,r3,sizeof(r3)-1U}};
    f->in=(vr_resource_envelope_input){.local=&f->local,.sampled_at="2026-12-23T06:00:00+00:00",.nvidia_at="2026-12-23T06:00:00Z",
        .intel_exists=f->files[5].p!=NULL,.intel_vendor=text(f->files[0]),.intel_pci=text(f->files[1]),.intel_slot=text(f->files[2]),.intel_driver=text(f->files[3]),
        .readiness=f->files[4].p,.readiness_len=f->files[4].n,.roles=roles,.role_count=3U,.now=1000};
    return f;
}
vr_resource_cache *vr_resource_test_fixture_cache(vr_resource_test_fixture *f,unsigned int capacity){
    return vr_resource_cache_create(capacity,vr_resource_test_fixture_clock,nv_collect,full_collect,f);
}
const char *vr_resource_test_fixture_body(const vr_resource_test_fixture *f,uint64_t token){
    return token>=1U&&token<=3U?f->snapshots[token-1U]:NULL;
}
void vr_resource_test_fixture_counts(const vr_resource_test_fixture *f,unsigned int *full,unsigned int *nv){*full=f->full_calls;*nv=f->nv_calls;}
void vr_resource_test_fixture_free(vr_resource_test_fixture *f){
    if(!f)return;
    close(f->proc_self);close(f->proc);close(f->cg);
    for(size_t i=0;i<6U;++i)free(f->files[i].p);
    for(size_t i=0;i<3U;++i)free(f->snapshots[i]);
    free(f->gpu.p);free(f->procs.p);free(f);
}
