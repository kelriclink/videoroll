#define _GNU_SOURCE
#include "videoroll/system_resource_local_collect.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>

/* The linked --wrap=read is intentionally a one-way synthetic injection
 * boundary. No __real_read exists here. A verified kernel regular FD is
 * opened by the actual adapter, then only known synthetic bytes are
 * supplied at the read call. Unexpected path/FD/read => assertion.
 * Private proc namespaces do NOT isolate host-global CPU/memory metrics.
 */
typedef struct {const char *path;const unsigned char *data;size_t n;} read_step;
static read_step reads[8];
static size_t count,index_at,offset,calls;
static bool interrupt_once;
static atomic_bool *cancel_on_read;
static int64_t first_stat_end;
static const char stat_a[]="cpu 10 0 10 80 0 0 0 0 0 0\n";
static const char stat_b[]="cpu 40 0 30 130 0 0 0 0 0 0\n";
static const char mem[]="MemTotal: 1024 kB\nMemAvailable: 512 kB\n";
static const char load[]="0.25 1.25 2.5 1/2 3\n";
static const char *const cg_names[]={"memory.max","memory.current","cpu.max"};
static const char *const cg_paths[]={"/sys/fs/cgroup/memory.max","/sys/fs/cgroup/memory.current","/sys/fs/cgroup/cpu.max"};
static const char *const cg_values[]={"1048576\n","524288\n","200000 100000\n"};
static const char *const cg_unlimited[]={"max\n","524288\n","max 100000\n"};
static void reset(void){
    count=index_at=offset=calls=0;interrupt_once=false;cancel_on_read=NULL;first_stat_end=-1;
}
static void add_bytes(const char *path,const void *data,size_t n){
    assert(count<sizeof(reads)/sizeof(reads[0]));
    reads[count++]=(read_step){path,data,n};
}
static void add(const char *path,const char *data){add_bytes(path,data,strlen(data));}
ssize_t __wrap_read(int fd,void *buf,size_t n){
    assert(index_at<count&&n>0);
    ++calls;
    const read_step *s=&reads[index_at];
    char fdpath[64],path[256];int written=snprintf(fdpath,sizeof(fdpath),"/proc/self/fd/%d",fd);
    assert(written>0&&(size_t)written<sizeof(fdpath));
    ssize_t got=readlink(fdpath,path,sizeof(path)-1U);assert(got>=0&&(size_t)got<sizeof(path)-1U);path[got]=0;
    assert(!strcmp(path,s->path));
    struct stat st;struct statfs fs;
    assert(!fstat(fd,&st)&&S_ISREG(st.st_mode)&&!fstatfs(fd,&fs));
    assert(!strncmp(path,"/proc/",6U)?fs.f_type==(long)PROC_SUPER_MAGIC:fs.f_type==(long)CGROUP2_SUPER_MAGIC);
    if(interrupt_once){interrupt_once=false;errno=EINTR;return -1;}
    if(!offset&&index_at==1U&&!strcmp(s->path,"/proc/stat")&&first_stat_end>=0)
        assert(vr_resource_local_monotonic_ms()-first_stat_end>=49);
    if(offset==s->n){
        if(index_at==0U&&!strcmp(s->path,"/proc/stat"))first_stat_end=vr_resource_local_monotonic_ms();
        ++index_at;offset=0;return 0;
    }
    size_t size=s->n-offset;if(size>n)size=n;if(size>512U)size=512U;
    if(s->n<512U&&size>5U)size=5U;
    memcpy(buf,s->data+offset,size);offset+=size;
    if(cancel_on_read)atomic_store(cancel_on_read,true);
    return (ssize_t)size;
}
static void different_ns(const char *path,const char *outside){
    char raw[128];ssize_t n=readlink(path,raw,sizeof(raw)-1U);assert(n>0);
    raw[n]=0;assert(strcmp(raw,outside));
}
static int64_t deadline(int64_t ms){int64_t now=vr_resource_local_monotonic_ms();assert(now>=0);return now+ms;}
static void no_fields(const vr_resource_local_snapshot *s){
    for(size_t i=0;i<11U;++i)assert(!s->owned[i]);
}
static void normal(const vr_resource_kernel_fd *proc,const vr_resource_kernel_fd *cg,unsigned mask,bool unlimited){
    reset();interrupt_once=true;
    add("/proc/stat",stat_a);add("/proc/stat",stat_b);add("/proc/meminfo",mem);add("/proc/loadavg",load);
    if(cg)for(size_t i=0;i<3U;++i)if(mask&(1U<<i))add(cg_paths[i],unlimited?cg_unlimited[i]:cg_values[i]);
    vr_resource_local_snapshot out;
    assert(vr_resource_local_collect_kernel(proc,cg,8U,deadline(2000),NULL,&out)==VR_LOCAL_COLLECT_OK);
    assert(index_at==count&&calls>count&&out.input.parallelism==8U);
    assert(!strcmp(out.owned[0],stat_a)&&!strcmp(out.owned[1],stat_b)&&!strcmp(out.owned[2],mem)&&!strcmp(out.owned[3],load));
    assert(!out.owned[6]&&!out.owned[7]&&!out.owned[9]&&!out.owned[10]); /* no v1 */
    for(size_t i=0;i<3U;++i){
        size_t at=i==2U?8U:4U+i;
        if(mask&(1U<<i))assert(out.owned[at]&&!strcmp(out.owned[at],unlimited?cg_unlimited[i]:cg_values[i]));
        else assert(!out.owned[at]);
    }
    char *body=NULL;assert(vr_resource_local_json(&out.input,&body)&&body);
    printf("VIEW %u %u %s\n",mask,unlimited?1U:0U,body);
    free(body);vr_resource_local_snapshot_clear(&out);no_fields(&out);
}
static void join(char *dst,size_t cap,const char *base,const char *name){
    int n=snprintf(dst,cap,"%s/%s",base,name);assert(n>0&&(size_t)n<cap);
}
#ifdef VR_RESOURCE_OWNED_CACHE_TEST
#include "videoroll/system_resource_local_sampler.h"
#include <time.h>
typedef struct {unsigned calls;bool enabled,fail;} profile_fixture;
static bool profile(void *arg,char **out){
    profile_fixture *f=arg;++f->calls;*out=strdup(f->enabled?"{\"use_intel_gpu\":true}":"{}");
    return *out&&!f->fail;
}
static vr_resource_json_snapshot *wait_json(vr_resource_cache_job *job){
    vr_resource_json_snapshot *value=NULL;
    for(unsigned i=0;i<3000U;++i){
        vr_resource_cache_state status=vr_resource_cache_poll_json(job,vr_resource_local_monotonic_ms(),&value);
        if(status!=VR_RESOURCE_PENDING){assert(status==VR_RESOURCE_OK&&value);return value;}
        struct timespec t={.tv_nsec=1000000L};(void)nanosleep(&t,NULL);
    }
    assert(!"owned job timeout");return NULL;
}
static void owned_fixture(const vr_resource_kernel_fd *proc){
    vr_resource_local_sampler sampler={proc,NULL,8U};
    vr_resource_cache *cache=vr_resource_local_sampler_create(4U,&sampler);assert(cache);
    profile_fixture f={0};vr_resource_cache_state state;
    reset();add("/proc/stat",stat_a);add("/proc/stat",stat_b);add("/proc/meminfo",mem);add("/proc/loadavg",load);
    vr_resource_cache_job *a=vr_resource_local_sampler_submit(cache,profile,&f,NULL,0U,2000U,&state);assert(a);
    vr_resource_cache_job *b=vr_resource_local_sampler_submit(cache,profile,&f,NULL,0U,2000U,&state);assert(b);
    vr_resource_json_snapshot *first=wait_json(a),*second=wait_json(b);
    assert(first==second&&index_at==count&&f.calls==2U);
    vr_resource_cache_job_free(a);vr_resource_cache_job_free(b);vr_resource_json_snapshot_release(second);
    f.fail=true;
    assert(!vr_resource_local_sampler_submit(cache,profile,&f,NULL,0U,2000U,&state)&&state==VR_RESOURCE_FAILED);
    assert(f.calls==3U);f.fail=false;f.enabled=true;
    reset();add("/proc/stat",stat_a);add("/proc/stat",stat_b);add("/proc/meminfo",mem);add("/proc/loadavg",load);
    a=vr_resource_local_sampler_submit(cache,profile,&f,NULL,0U,2000U,&state);assert(a);
    second=wait_json(a);assert(second!=first&&index_at==count&&f.calls==4U);
    vr_resource_cache_job_free(a);
    vr_resource_cache_stop(cache);assert(vr_resource_cache_wait_stopped(cache,3000U));assert(vr_resource_cache_destroy(cache));
    assert(!strcmp(vr_resource_json_snapshot_body(first),vr_resource_json_snapshot_body(second)));
    vr_resource_json_snapshot_release(first);vr_resource_json_snapshot_release(second);
    puts("PASS actual owned local JSON sampler shared profile-before-cache, failure-held fresh cache, key change, retained refs after drain");
}
#endif
int main(int argc,char **argv){
    assert(argc==3);different_ns("/proc/self/ns/mnt",argv[1]);different_ns("/proc/self/ns/pid",argv[2]);assert(getpid()==1);
    vr_resource_kernel_fd *proc=vr_resource_kernel_root_open(VR_RESOURCE_PROC_ROOT);assert(proc);
    vr_resource_kernel_fd *process=vr_resource_kernel_proc_process(proc);assert(process);
    assert(vr_resource_kernel_is_proc_root(proc)&&!vr_resource_kernel_is_proc_root(process));
    normal(proc,NULL,0U,false);
#ifdef VR_RESOURCE_OWNED_CACHE_TEST
    owned_fixture(proc);
#endif
    vr_resource_local_snapshot out;
    reset();
    assert(vr_resource_local_collect_kernel(process,NULL,8U,deadline(1000),NULL,&out)==VR_LOCAL_COLLECT_FAILED);
    assert(vr_resource_local_collect_kernel(NULL,NULL,8U,deadline(1000),NULL,&out)==VR_LOCAL_COLLECT_FAILED);
    assert(vr_resource_local_collect_kernel(proc,proc,8U,deadline(1000),NULL,&out)==VR_LOCAL_COLLECT_FAILED);
    atomic_bool flag=ATOMIC_VAR_INIT(true);
    assert(vr_resource_local_collect_kernel(proc,NULL,8U,deadline(1000),&flag,&out)==VR_LOCAL_COLLECT_CANCELLED);
    assert(vr_resource_local_collect_kernel(proc,NULL,8U,deadline(0),NULL,&out)==VR_LOCAL_COLLECT_TIMEOUT);
    assert(vr_resource_local_collect_kernel(proc,NULL,8U,deadline(11000),NULL,&out)==VR_LOCAL_COLLECT_FAILED);
    assert(!calls);no_fields(&out);
    reset();add("/proc/stat",stat_a);atomic_store(&flag,false);cancel_on_read=&flag;
    assert(vr_resource_local_collect_kernel(proc,NULL,8U,deadline(1000),&flag,&out)==VR_LOCAL_COLLECT_CANCELLED);
    assert(calls==1U);no_fields(&out);
    reset();add("/proc/stat",stat_a);
    assert(vr_resource_local_collect_kernel(proc,NULL,8U,deadline(10),NULL,&out)==VR_LOCAL_COLLECT_TIMEOUT);
    assert(index_at<=1U);no_fields(&out);

    /* Missing/invalid fields preserve original null/fallback semantics.
     * No second stat read on malformed first; NUL and cap+1 refuse whole
     * respective input. Large synthetic buffer is never a mounted file.
     */
    static const unsigned char nul_mem[]={'M','e','m','T','o','t','a','l',':',0,'1'};
    static unsigned char too_large[4097];memset(too_large,'1',sizeof(too_large));
    reset();add("/proc/stat","cpu malformed");
    add_bytes("/proc/meminfo",nul_mem,sizeof(nul_mem));add_bytes("/proc/loadavg",too_large,sizeof(too_large));
    assert(vr_resource_local_collect_kernel(proc,NULL,8U,deadline(1000),NULL,&out)==VR_LOCAL_COLLECT_OK);
    assert(out.owned[0]&&!out.owned[1]&&!out.owned[2]&&!out.owned[3]&&index_at==2U&&offset==sizeof(too_large));
    vr_resource_local_snapshot_clear(&out);

    char root[]="/tmp/vr-resource-collect-kernel-XXXXXX";assert(mkdtemp(root));
    char file[256],fifo[256],cgdir[256];
    join(file,sizeof(file),root,"inert");join(fifo,sizeof(fifo),root,"pipe");join(cgdir,sizeof(cgdir),root,"cgroup2");
    int fd=open(file,O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);assert(fd>=0);
    const char seeded[]="synthetic mount must never enter read\n";
    assert(write(fd,seeded,sizeof(seeded)-1U)==(ssize_t)(sizeof(seeded)-1U));assert(!close(fd));
    assert(!mkfifo(fifo,0600));assert(!mkdir(cgdir,0700));
    vr_resource_kernel_fd *cg=NULL;unsigned mask=0;
    int cgns=unshare(CLONE_NEWCGROUP);
    int cgmount=cgns?-1:mount("none",cgdir,"cgroup2",MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC,NULL);
    if(!cgns&&!cgmount){
        assert(!mount(cgdir,"/sys/fs/cgroup",NULL,MS_BIND,NULL));
        cg=vr_resource_kernel_root_open(VR_RESOURCE_CGROUP_ROOT);assert(vr_resource_kernel_is_cgroup2_root(cg));
        struct statvfs vfs;assert(!fstatvfs(vr_resource_kernel_borrow(cg),&vfs)&&(vfs.f_flag&ST_RDONLY));
        for(size_t i=0;i<3U;++i){
            vr_resource_kernel_fd *child=vr_resource_kernel_child(cg,cg_names[i],VR_RESOURCE_KERNEL_REGULAR);
            if(child){mask|=1U<<i;vr_resource_kernel_close(child);}
        }
        normal(proc,cg,mask,false);normal(proc,cg,mask,true);
        reset();assert(vr_resource_local_collect_kernel(cg,NULL,8U,deadline(1000),NULL,&out)==VR_LOCAL_COLLECT_FAILED&&!calls);
        printf("CGROUP2_ACTUAL_FD_MASK %u (synthetic read bytes only)\n",mask);
    }else puts("SKIP new private cgroup2 positive; no enclosing cgroup data opened");
    /* Every possible metric is overmounted privately with a fake regular
     * file, FIFO or same-FS bind. Guarded opens must refuse them; the
     * wrapped read count must stay zero (no fallback to unguarded open).
     */
    assert(!mount(file,"/proc/stat",NULL,MS_BIND,NULL));
    assert(!mount(fifo,"/proc/meminfo",NULL,MS_BIND,NULL));
    assert(!mount("/proc/1/stat","/proc/loadavg",NULL,MS_BIND,NULL));
    for(size_t i=0;i<3U;++i)if(mask&(1U<<i))assert(!mount(i==1U?fifo:file,cg_paths[i],NULL,MS_BIND,NULL));
    reset();assert(vr_resource_local_collect_kernel(proc,cg,8U,deadline(1000),NULL,&out)==VR_LOCAL_COLLECT_OK);
    assert(!calls);no_fields(&out);assert(out.input.parallelism==8U);
    vr_resource_local_snapshot_clear(&out);
    for(size_t i=0;i<3U;++i)if(mask&(1U<<i))assert(!umount2(cg_paths[i],MNT_DETACH));
    assert(!umount2("/proc/loadavg",MNT_DETACH));assert(!umount2("/proc/meminfo",MNT_DETACH));assert(!umount2("/proc/stat",MNT_DETACH));
    if(cg){vr_resource_kernel_close(cg);assert(!umount2("/sys/fs/cgroup",MNT_DETACH));assert(!umount2(cgdir,MNT_DETACH));}
    vr_resource_kernel_close(process);vr_resource_kernel_close(proc);
    assert(!unlink(file));assert(!unlink(fifo));assert(!rmdir(cgdir));assert(!rmdir(root));
    puts("PASS actual pinned FD collector path, injected read only, wrong root/cancel/deadline/cap/NUL/CPU-delay and all fake overmounts zero reads");
    return 0;
}
