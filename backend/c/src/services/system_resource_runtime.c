#define _GNU_SOURCE
#include "videoroll/system_resource_runtime.h"
#include "videoroll/system_resource_settings.h"
#include "videoroll/system_resource_envelope.h"
#include "videoroll/system_resource_parallelism.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <net/if.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

struct vr_resource_runtime {char *storage;vr_resource_cache *cache;
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    int fixture;char *bin;char ns[128];
#endif
};
typedef struct {unsigned char *p;size_t n;} blob;
static int64_t monotonic(void *unused){(void)unused;return vr_resource_local_monotonic_ms();}
static bool live(int64_t deadline,const atomic_bool *cancel){
    int64_t now=monotonic(NULL);return now>=0&&now<deadline&&(!cancel||!atomic_load(cancel));
}
static bool utc(char out[48],int64_t *seconds){
    struct timespec t;struct tm tm;
    if(clock_gettime(CLOCK_REALTIME,&t)||!gmtime_r(&t.tv_sec,&tm))return false;
    size_t n=strftime(out,48,"%Y-%m-%dT%H:%M:%S",&tm);
    if(!n||snprintf(out+n,48U-n,".%09ld+00:00",t.tv_nsec)<0)return false;
    if(seconds)*seconds=(int64_t)t.tv_sec;
    return true;
}
static int nofollow(int parent,const char *path,unsigned flags){
    struct open_how how={.flags=flags,.resolve=RESOLVE_NO_MAGICLINKS|RESOLVE_NO_SYMLINKS};
    if(parent!=AT_FDCWD)how.resolve|=RESOLVE_BENEATH|RESOLVE_NO_XDEV;
    return (int)syscall(SYS_openat2,parent,path,&how,sizeof(how));
}
static bool fs_type(int fd,long expected){struct statfs st;return fd>=0&&!fstatfs(fd,&st)&&st.f_type==expected;}
static bool valid_utf8(const unsigned char *s,size_t n){
    if(n>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT(s,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
/* Never log or retain raw private process data outside this bounded call. */
static blob read_bounded(int fd,size_t cap,int64_t deadline,const atomic_bool *cancel){
    blob b={0};struct stat st;
    if(fd<0||fstat(fd,&st)||!S_ISREG(st.st_mode))return b;
    b.p=malloc(cap+2U);if(!b.p)return b;
    while(b.n<=cap){
        if(!live(deadline,cancel))goto fail;
        ssize_t n=read(fd,b.p+b.n,cap+1U-b.n);
        if(n<0&&errno==EINTR)continue;
        if(n<0)goto fail;
        if(!n){b.p[b.n]=0;return b;}
        b.n+=(size_t)n;
        if(b.n>cap){b.p[b.n]=0;return b;}
    }
fail:free(b.p);return (blob){0};
}
static blob fixed_child(int parent,const char *name,size_t cap,int64_t deadline,const atomic_bool *cancel){
    if(parent<0)return (blob){0};
    int fd=nofollow(parent,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    blob b=read_bounded(fd,cap,deadline,cancel);if(fd>=0)close(fd);return b;
}
static void clear(blob *b){free(b->p);*b=(blob){0};}
static void erase(blob *b){if(b->p)explicit_bzero(b->p,b->n);clear(b);}
static const char *text(blob *b,size_t cap){
    return b->p&&b->n<=cap&&!memchr(b->p,0,b->n)&&valid_utf8(b->p,b->n)?(char*)b->p:NULL;
}
static void trim(blob *b){
    if(!text(b,4096U)){clear(b);return;}
    int32_t a=0,z=(int32_t)b->n;
    while(a<z){int32_t i=a;UChar32 cp;U8_NEXT(b->p,i,z,cp);if(!u_isUWhiteSpace(cp))break;a=i;}
    while(a<z){int32_t i=z;UChar32 cp;U8_PREV(b->p,a,i,cp);if(!u_isUWhiteSpace(cp))break;z=i;}
    memmove(b->p,b->p+a,(size_t)(z-a));b->n=(size_t)(z-a);b->p[b->n]=0;
}
typedef struct {vr_resource_probe_kind kind;const char *path;const atomic_bool *cancel;blob output;vr_resource_runtime *runtime;} probe_job;
static void *run_probe(void *arg){
    probe_job *j=arg;char *out=NULL;size_t n=0;
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    if(vr_resource_probe_test_run(j->runtime->bin,j->runtime->ns,j->kind,j->path,j->cancel,&out,&n)==VR_PROBE_OK)
#else
    if(vr_resource_probe_live_run(j->kind,j->path,j->cancel,&out,&n)==VR_PROBE_OK)
#endif
        j->output=(blob){(unsigned char*)out,n};
    return NULL;
}
static bool launch(pthread_t *thread,probe_job *job){return pthread_create(thread,NULL,run_probe,job)==0;}
static void join(pthread_t thread,bool started){if(started)(void)pthread_join(thread,NULL);}
static bool pid_column(const unsigned char *p,size_t n,uint32_t *pid){
    const unsigned char *comma=memchr(p,',',n);
    if(!comma)return false;size_t count=(size_t)(comma-p);
    if(!valid_utf8(p,count))return false;
    int32_t a=0,z=(int32_t)count;
    while(a<z){int32_t i=a;UChar32 cp;U8_NEXT(p,i,z,cp);if(!u_isUWhiteSpace(cp))break;a=i;}
    while(a<z){int32_t i=z;UChar32 cp;U8_PREV(p,a,i,cp);if(!u_isUWhiteSpace(cp))break;z=i;}
    if(a<z&&p[a]=='+')++a;if(a>=z)return false;
    uint64_t v=0;
    for(;a<z;++a){if(p[a]<'0'||p[a]>'9')return false;v=v*10U+(unsigned)(p[a]-'0');if(v>UINT32_MAX)return false;}
    *pid=(uint32_t)v;return true;
}
static bool nvidia(void *arg,int64_t deadline,const atomic_bool *cancel,char **body){
    vr_resource_runtime *r=arg;*body=NULL;if(!live(deadline,cancel))return false;
    probe_job gpu={VR_PROBE_NVIDIA_GPU,NULL,cancel,{0},r},procs={VR_PROBE_NVIDIA_PROCESSES,NULL,cancel,{0},r};
    pthread_t a={0},b={0};bool sa=launch(&a,&gpu),sb=launch(&b,&procs);
    if(!sa||!sb){join(a,sa);join(b,sb);clear(&gpu.output);clear(&procs.output);return false;}
    join(a,sa);join(b,sb);
    vr_resource_role_specimen roles[64]={0};blob specimens[64]={0};size_t count=0;
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    int temporary_proc=nofollow(r->fixture,"proc",O_DIRECTORY|O_PATH|O_CLOEXEC|O_NOFOLLOW);
#else
    vr_resource_kernel_fd *proc=vr_resource_kernel_root_open(VR_RESOURCE_PROC_ROOT);
#endif
    const unsigned char *p=procs.output.p;size_t rem=procs.output.n;
    for(size_t lines=0;gpu.output.p&&p&&rem&&lines<64U&&live(deadline,cancel);++lines){
        const unsigned char *nl=memchr(p,'\n',rem);size_t n=nl?(size_t)(nl-p):rem;uint32_t pid;
        if(pid_column(p,n,&pid)){
            char name[16];snprintf(name,sizeof(name),"%u",pid);
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
            int dir=temporary_proc<0?-1:nofollow(temporary_proc,name,O_DIRECTORY|O_PATH|O_CLOEXEC|O_NOFOLLOW);
            specimens[count]=fixed_child(dir,"cmdline",64U*1024U,deadline,cancel);
            if(dir>=0)close(dir);
#else
            vr_resource_kernel_fd *dir=vr_resource_kernel_child(proc,name,VR_RESOURCE_KERNEL_DIRECTORY);
            vr_resource_kernel_fd *fd=vr_resource_kernel_child(dir,"cmdline",VR_RESOURCE_KERNEL_REGULAR);
            specimens[count]=read_bounded(vr_resource_kernel_borrow(fd),64U*1024U,deadline,cancel);
            vr_resource_kernel_close(fd);vr_resource_kernel_close(dir);
#endif
            roles[count]=(vr_resource_role_specimen){pid,specimens[count].p,specimens[count].n};++count;
        }
        size_t used=n+(nl?1U:0U);p+=used;rem-=used;
    }
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    if(temporary_proc>=0)close(temporary_proc);
#else
    vr_resource_kernel_close(proc);
#endif
    char stamp[48];
    vr_resource_envelope_input in={.gpu=gpu.output.p,.gpu_len=gpu.output.n,.procs=procs.output.p,
        .procs_len=procs.output.n,.roles=roles,.role_count=count,.nvidia_at=stamp};
    bool ok=live(deadline,cancel)&&utc(stamp,NULL)&&vr_resource_nvidia_envelope_project(&in,body);
    for(size_t i=0;i<count;++i)erase(&specimens[i]);
    clear(&gpu.output);clear(&procs.output);return ok&&live(deadline,cancel);
}
typedef struct {bool exists;blob vendor,pci;char *slot,*driver,*pmu;} intel;
static bool device_valid(const char *s){
    const char *prefix="/dev/dri/renderD";size_t n=strlen(prefix);
    return s&&strlen(s)<=255U&&!strncmp(s,prefix,n)&&s[n]&&strspn(s+n,"0123456789")==strlen(s+n);
}
static char *basename_copy(const char *p){
    const char *last=strrchr(p,'/');return last&&last[1]?strdup(last+1):NULL;
}
/* Canonicalize only the kernel's fixed DRM device symlink; resolve into
 * /sys/devices, then use nofollow component traversal and verify sysfs. */
static intel intel_sample(vr_resource_runtime *r,const char *device,int64_t deadline,const atomic_bool *cancel){
    intel out={0};if(!device_valid(device)||!live(deadline,cancel))return out;
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    blob exists=fixed_child(r->fixture,"exists",16U,deadline,cancel);
    out.exists=exists.p!=NULL;clear(&exists);if(!out.exists)return out;
    out.vendor=fixed_child(r->fixture,"vendor",4096U,deadline,cancel);trim(&out.vendor);
    if(out.vendor.p&&!strcmp((char*)out.vendor.p,"0x8086")){
        out.pci=fixed_child(r->fixture,"pci",4096U,deadline,cancel);trim(&out.pci);
        blob slot=fixed_child(r->fixture,"slot",4096U,deadline,cancel),driver=fixed_child(r->fixture,"driver",4096U,deadline,cancel);
        trim(&slot);trim(&driver);out.slot=(char*)slot.p;out.driver=(char*)driver.p;
        (void)vr_resource_pmu_test_sample(r->bin,r->ns,device,cancel,&out.pmu);
    }
    return out;
#else
    (void)r;
    int node=nofollow(AT_FDCWD,device,O_PATH|O_CLOEXEC|O_NOFOLLOW);
    struct stat st;
    if(node<0||fstat(node,&st)||!S_ISCHR(st.st_mode)||major(st.st_rdev)!=226U){if(node>=0)close(node);return out;}
    close(node);out.exists=true;
    char path[512];const char *name=strrchr(device,'/');
    if(!name||snprintf(path,sizeof(path),"/sys/class/drm%s/device",name)<0)return out;
    int drm=nofollow(AT_FDCWD,"/sys/class/drm",O_PATH|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(!fs_type(drm,SYSFS_MAGIC)){if(drm>=0)close(drm);return out;}close(drm);
    char *resolved=realpath(path,NULL);if(!resolved)return out;
    if(strncmp(resolved,"/sys/devices/",13U)){free(resolved);return out;}
    int dir=nofollow(AT_FDCWD,resolved,O_PATH|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(!fs_type(dir,SYSFS_MAGIC)){if(dir>=0)close(dir);free(resolved);return out;}
    out.vendor=fixed_child(dir,"vendor",4096U,deadline,cancel);trim(&out.vendor);
    if(out.vendor.p&&!strcmp((char*)out.vendor.p,"0x8086")){
        out.pci=fixed_child(dir,"device",4096U,deadline,cancel);trim(&out.pci);
        out.slot=basename_copy(resolved);
        char driver[4097];ssize_t n=readlinkat(dir,"driver",driver,sizeof(driver)-1U);
        if(n>0&&n<(ssize_t)sizeof(driver)-1&&valid_utf8((unsigned char*)driver,(size_t)n)){
            driver[n]=0;out.driver=basename_copy(driver);
        }
        if(live(deadline,cancel))(void)vr_resource_pmu_live_sample(device,cancel,&out.pmu);
    }
    close(dir);free(resolved);return out;
#endif
}
static void intel_clear(intel *i){clear(&i->vendor);clear(&i->pci);free(i->slot);free(i->driver);free(i->pmu);}
static blob readiness(vr_resource_runtime *r,int64_t deadline,const atomic_bool *cancel){
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    return fixed_child(r->fixture,"readiness",4096U,deadline,cancel);
#else
    (void)r;
    const char *configured=getenv("GPU_READINESS_PATH");
    if(!configured||!*configured)configured="/run/videoroll-gpu-readiness.json";
    if(configured[0]!='/'||strlen(configured)>4096U)return (blob){0};
    char path[4097];strcpy(path,configured);char *name=strrchr(path,'/');
    if(!name||!name[1])return (blob){0};
    *name++=0;
    int dir=nofollow(AT_FDCWD,*path?path:"/",O_PATH|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(dir<0)return (blob){0};
    struct stat st;int fd=-1;
    if(!fstat(dir,&st)&&st.st_uid==0&&!(st.st_mode&0022U))
        fd=nofollow(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    close(dir);blob b={0};
    if(fd>=0){if(!fstat(fd,&st)&&st.st_uid==0&&!(st.st_mode&0022U)&&S_ISREG(st.st_mode))
        b=read_bounded(fd,4096U,deadline,cancel);close(fd);}
    return b;
#endif
}
static bool sample(void *arg,const char *key,int64_t deadline,const atomic_bool *cancel,const char *nv,char **body){
    vr_resource_runtime *r=arg;*body=NULL;if(!live(deadline,cancel))return false;
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    int proc=nofollow(r->fixture,"proc",O_DIRECTORY|O_PATH|O_CLOEXEC|O_NOFOLLOW);
    int cg=nofollow(r->fixture,"cg",O_DIRECTORY|O_PATH|O_CLOEXEC|O_NOFOLLOW);
    int self=proc<0?-1:nofollow(proc,"self",O_DIRECTORY|O_PATH|O_CLOEXEC|O_NOFOLLOW);
    uint64_t cores=vr_resource_parallelism_estimate(self,cg,NULL,0U);if(self>=0)close(self);
#else
    vr_resource_kernel_fd *proc=vr_resource_kernel_root_open(VR_RESOURCE_PROC_ROOT);
    vr_resource_kernel_fd *cg=vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_ROOT);
    if(cg&&!vr_resource_kernel_is_cgroup2_root(cg)){vr_resource_kernel_close(cg);cg=NULL;}
    vr_resource_kernel_fd *cpu=vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_V1_CPU),*mem=vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_V1_MEMORY),*acct=vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_V1_CPUACCT);
    if(cpu&&!vr_resource_kernel_is_cgroup1_root(cpu,proc,VR_RESOURCE_CGROUP_V1_CPU)){vr_resource_kernel_close(cpu);cpu=NULL;}
    if(mem&&!vr_resource_kernel_is_cgroup1_root(mem,proc,VR_RESOURCE_CGROUP_V1_MEMORY)){vr_resource_kernel_close(mem);mem=NULL;}
    if(acct&&!vr_resource_kernel_is_cgroup1_root(acct,proc,VR_RESOURCE_CGROUP_V1_CPUACCT)){vr_resource_kernel_close(acct);acct=NULL;}
    vr_resource_kernel_fd *self=vr_resource_kernel_proc_process(proc);
    vr_resource_parallelism_mount mounts[2]={{"/sys/fs/cgroup/cpu",vr_resource_kernel_borrow(cpu)},{"/sys/fs/cgroup/cpu,cpuacct",vr_resource_kernel_borrow(acct)}};
    uint64_t cores=vr_resource_parallelism_estimate(vr_resource_kernel_borrow(self),vr_resource_kernel_borrow(cg),mounts,2U);
    vr_resource_kernel_close(self);vr_resource_kernel_close(acct);
#endif
    probe_job disk_root={VR_PROBE_DF,"/",cancel,{0},r},disk_media={VR_PROBE_DF,r->storage,cancel,{0},r};
    pthread_t a={0},b={0};bool sa=launch(&a,&disk_root),sb=launch(&b,&disk_media);
    vr_resource_local_snapshot snapshot={0};
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    bool ok=sa&&sb&&vr_resource_local_collect(proc,cg,cores,deadline,cancel,&snapshot)==VR_LOCAL_COLLECT_OK;
    if(proc>=0)close(proc);if(cg>=0)close(cg);
#else
    bool ok=sa&&sb&&vr_resource_local_collect_kernel_v1(proc,cg,cpu,mem,cores,deadline,cancel,&snapshot)==VR_LOCAL_COLLECT_OK;
    vr_resource_kernel_close(proc);vr_resource_kernel_close(cg);vr_resource_kernel_close(cpu);vr_resource_kernel_close(mem);
#endif
    intel gpu={0};blob ready={0};
    if(ok&&live(deadline,cancel)){gpu=intel_sample(r,key,deadline,cancel);ready=readiness(r,deadline,cancel);}
    join(a,sa);join(b,sb);
    char stamp[48];int64_t now=0;
    snapshot.input.df_root=text(&disk_root.output,128U*1024U);
    snapshot.input.df_media=text(&disk_media.output,128U*1024U);
    snapshot.input.media_path=r->storage;
    vr_resource_envelope_input in={.local=&snapshot.input,.sampled_at=stamp,.device_key=key,
        .intel_exists=gpu.exists,.intel_vendor=(char*)gpu.vendor.p,.intel_pci=(char*)gpu.pci.p,
        .intel_slot=gpu.slot,.intel_driver=gpu.driver,.pmu_json=gpu.pmu,
        .readiness=ready.p,.readiness_len=ready.n};
    ok=ok&&live(deadline,cancel)&&utc(stamp,&now);
    in.now=now;if(ok)ok=vr_resource_envelope_project_cached_nvidia(&in,nv,body);
    vr_resource_local_snapshot_clear(&snapshot);clear(&disk_root.output);clear(&disk_media.output);
    intel_clear(&gpu);clear(&ready);return ok&&live(deadline,cancel);
}
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
/* This code exists only in the separate EXCLUDE_FROM_ALL test binary.
 * Fixture path is never used by the installed executable. Verify actual
 * net and mount isolation before admitting any synthetic provider. */
static bool fixture_open(vr_resource_runtime *r){
    const char *root=getenv("VR_RESOURCE_TEST_ROOT"),*parent=getenv("VR_RESOURCE_TEST_PARENT_MNT"),*net=getenv("VR_RESOURCE_TEST_PARENT_NET");
    if(!root||strncmp(root,"/tmp/vr-resource-probe-",23U)||!parent||!net)return false;
    ssize_t n=readlink("/proc/self/ns/mnt",r->ns,sizeof(r->ns)-1U);
    if(n<=0||n>=(ssize_t)sizeof(r->ns)-1)return false;r->ns[n]=0;
    if(!strcmp(r->ns,parent))return false;
    char pid1_mnt[128];n=readlink("/proc/1/ns/mnt",pid1_mnt,sizeof(pid1_mnt)-1U);
    if(n<=0||n>=127)return false;pid1_mnt[n]=0;
    if(!strcmp(r->ns,pid1_mnt))return false;
    char netns[128],pid1[128];n=readlink("/proc/self/ns/net",netns,sizeof(netns)-1U);
    if(n<=0||n>=127)return false;netns[n]=0;
    if(!strcmp(netns,net))return false;
    n=readlink("/proc/1/ns/net",pid1,sizeof(pid1)-1U);
    if(n<=0||n>=127)return false;pid1[n]=0;
    if(!strcmp(netns,pid1))return false;
    struct if_nameindex *ifs=if_nameindex();if(!ifs)return false;
    bool lo=false,other=false;
    for(struct if_nameindex *it=ifs;it->if_index;++it){if(!strcmp(it->if_name,"lo"))lo=true;else other=true;}
    if_freenameindex(ifs);if(!lo||other)return false;
    r->fixture=nofollow(AT_FDCWD,root,O_DIRECTORY|O_PATH|O_CLOEXEC|O_NOFOLLOW);
    int64_t now=monotonic(NULL);blob marker=fixed_child(r->fixture,".vr_envelope_fixture",32U,now+1000,NULL);
    bool ok=marker.p&&marker.n==14U&&!memcmp(marker.p,"synthetic-only",14U);clear(&marker);
    if(!ok)return false;
    return asprintf(&r->bin,"%s/bin",root)>=0;
}
#endif
vr_resource_runtime *vr_resource_runtime_create(const char *storage){
    if(!storage||storage[0]!='/'||strnlen(storage,4097U)>4096U)return NULL;
    vr_resource_runtime *r=calloc(1,sizeof(*r));if(!r)return NULL;
    r->storage=strdup(storage);
    if(!r->storage){free(r);return NULL;}
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    r->fixture=-1;
    if(!fixture_open(r)){if(r->fixture>=0)close(r->fixture);free(r->bin);free(r->storage);free(r);return NULL;}
#endif
    r->cache=vr_resource_cache_create_json_nvidia(4U,monotonic,nvidia,sample,r);
    if(!r->cache){
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
        close(r->fixture);free(r->bin);
#endif
        free(r->storage);free(r);return NULL;
    }
    return r;
}
void vr_resource_runtime_destroy(vr_resource_runtime *r){
    if(!r)return;
    vr_resource_cache_stop(r->cache);
    /* Context stays owned until worker exits; never free a still-live callback. */
    while(!vr_resource_cache_wait_stopped(r->cache,1000U)){}
    if(!vr_resource_cache_destroy(r->cache))return;
#ifdef VR_RESOURCE_RUNTIME_FIXTURE
    close(r->fixture);free(r->bin);
#endif
    free(r->storage);free(r);
}
int vr_resource_runtime_read(vr_resource_runtime *r,vr_db_pool *db,const atomic_bool *cancel,char **body){
    *body=NULL;if(!r)return 500;
    const char *env=getenv("INTEL_GPU_RENDER_DEVICE");size_t n=env?strnlen(env,4097U):0;
    vr_resource_cache_state state;vr_error error;
    vr_resource_cache_job *job=vr_resource_local_sampler_submit_db(r->cache,db,(const unsigned char*)env,n,9500U,cancel,&state,&error);
    if(!job)return error.code==VR_ERROR_NONE?503:500;
    vr_resource_json_snapshot *snapshot=NULL;
    do{
        if(cancel&&atomic_load(cancel)){vr_resource_cache_cancel(job);break;}
        state=vr_resource_cache_poll_json(job,monotonic(NULL),&snapshot);
        if(state==VR_RESOURCE_PENDING){struct timespec d={.tv_nsec=10000000L};nanosleep(&d,NULL);}
    }while(state==VR_RESOURCE_PENDING);
    if(snapshot){*body=strdup(vr_resource_json_snapshot_body(snapshot));vr_resource_json_snapshot_release(snapshot);}
    vr_resource_cache_job_free(job);return *body?200:503;
}
