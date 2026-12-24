#define _POSIX_C_SOURCE 200809L
#include "system_resource_local_collect_core.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PROC_CAP (512U*1024U)
#define SMALL_CAP 4096U
#define MAX_BUDGET_MS 10000LL
#define CPU_DELAY_MS 50LL
int64_t vr_resource_local_monotonic_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)||t.tv_sec<0||(uint64_t)t.tv_sec>INT64_MAX/1000U)return -1;
    int64_t seconds=(int64_t)t.tv_sec*1000LL,ms=t.tv_nsec/1000000LL;
    return seconds>INT64_MAX-ms?-1:seconds+ms;
}
static vr_resource_local_collect_result check(int64_t deadline,const atomic_bool *cancelled){
    if(cancelled&&atomic_load(cancelled))return VR_LOCAL_COLLECT_CANCELLED;
    int64_t now=vr_resource_local_monotonic_ms();
    if(now<0)return VR_LOCAL_COLLECT_FAILED;
    return now>=deadline?VR_LOCAL_COLLECT_TIMEOUT:VR_LOCAL_COLLECT_OK;
}
static bool directory(int fd){
    struct stat st;return fd>=0&&!fstat(fd,&st)&&S_ISDIR(st.st_mode);
}
static int subdir(int fd,const char *name){
    if(fd<0)return -1;
    return openat(fd,name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
}
/* The adapter owns the handle and its close operation. Both modes use the
 * same bounded cap+1 read, NUL rejection, cancellation and deadline;
 * kernel mode opens only on verified same-mount proc/cgroup2 handles.
 * O_NONBLOCK and deadline checks around syscalls do not guarantee a hard
 * deadline if the kernel itself blocks; no arbitrary filesystem mounts.
 */
static vr_resource_local_collect_result read_field(vr_local_open open_field,vr_local_close close_field,
    void *context,vr_local_field field,size_t cap,int64_t deadline,const atomic_bool *cancelled,char **out){
    *out=NULL;
    vr_resource_local_collect_result r=check(deadline,cancelled);
    if(r!=VR_LOCAL_COLLECT_OK)return r;
    vr_local_open_field handle=open_field(context,field);
    int fd=handle.fd;
    if(fd<0){if(handle.owner)close_field(context,handle);return check(deadline,cancelled);}
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close_field(context,handle);return check(deadline,cancelled);}
    char *s=malloc(cap+1U);if(!s){close_field(context,handle);return VR_LOCAL_COLLECT_FAILED;}
    size_t used=0;bool readable=true;
    while(used<=cap){
        r=check(deadline,cancelled);if(r!=VR_LOCAL_COLLECT_OK)break;
        ssize_t n=read(fd,s+used,cap+1U-used);
        if(n<0&&errno==EINTR)continue;
        if(n<0){readable=false;break;}
        if(!n)break;
        used+=(size_t)n;
        if(used>cap){readable=false;break;}
    }
    close_field(context,handle);
    if(r==VR_LOCAL_COLLECT_OK)r=check(deadline,cancelled);
    if(r==VR_LOCAL_COLLECT_OK&&readable&&!memchr(s,0,used)){s[used]=0;*out=s;}
    else free(s);
    return r;
}
static vr_resource_local_collect_result cpu_delay(int64_t deadline,const atomic_bool *cancelled){
    int64_t start=vr_resource_local_monotonic_ms();
    if(start<0||start>INT64_MAX-CPU_DELAY_MS)return VR_LOCAL_COLLECT_FAILED;
    int64_t end=start+CPU_DELAY_MS;
    for(;;){
        vr_resource_local_collect_result r=check(deadline,cancelled);
        if(r!=VR_LOCAL_COLLECT_OK)return r;
        int64_t now=vr_resource_local_monotonic_ms();if(now<0)return VR_LOCAL_COLLECT_FAILED;
        if(now>=end)return VR_LOCAL_COLLECT_OK;
        int64_t until=now+5LL;
        if(until>end)until=end;
        if(until>deadline)until=deadline;
        struct timespec t={.tv_sec=(time_t)(until/1000LL),.tv_nsec=(long)(until%1000LL)*1000000L};
        int rc=clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&t,NULL);
        if(rc&&rc!=EINTR)return VR_LOCAL_COLLECT_FAILED;
    }
}
void vr_resource_local_snapshot_clear(vr_resource_local_snapshot *out){
    if(!out)return;
    for(size_t i=0;i<11U;++i)free(out->owned[i]);
    *out=(vr_resource_local_snapshot){0};
}
vr_resource_local_collect_result vr_resource_local_collect_core(vr_local_open open_field,
    vr_local_close close_field,void *context,bool v1,uint64_t cores,int64_t deadline,
    const atomic_bool *cancelled,vr_resource_local_snapshot *out){
    if(!out)return VR_LOCAL_COLLECT_FAILED;
    *out=(vr_resource_local_snapshot){0};
    int64_t now=vr_resource_local_monotonic_ms();
    if(now<0||deadline<0||(deadline>now&&deadline-now>MAX_BUDGET_MS)||!open_field||!close_field)return VR_LOCAL_COLLECT_FAILED;
    vr_resource_local_collect_result r=check(deadline,cancelled);
    if(r!=VR_LOCAL_COLLECT_OK)return r;
#define READ(index,field,cap) do{r=read_field(open_field,close_field,context,field,cap,deadline,cancelled,&out->owned[index]);if(r!=VR_LOCAL_COLLECT_OK)goto fail;}while(0)
    READ(0,VR_LOCAL_CPU_STAT,PROC_CAP);
    if(vr_resource_local_cpu_valid(out->owned[0])){
        r=cpu_delay(deadline,cancelled);if(r!=VR_LOCAL_COLLECT_OK)goto fail;
        READ(1,VR_LOCAL_CPU_STAT,PROC_CAP);
    }
    READ(2,VR_LOCAL_MEMINFO,PROC_CAP);
    READ(3,VR_LOCAL_LOADAVG,SMALL_CAP);
    READ(4,VR_LOCAL_MEM_V2_MAX,SMALL_CAP);
    READ(5,VR_LOCAL_MEM_V2_CURRENT,SMALL_CAP);
    if(v1&&!vr_resource_local_cgroup_v2_valid(out->owned[4],out->owned[5])){
        READ(6,VR_LOCAL_MEM_V1_MAX,SMALL_CAP);
        READ(7,VR_LOCAL_MEM_V1_CURRENT,SMALL_CAP);
    }
    READ(8,VR_LOCAL_CPU_V2_MAX,SMALL_CAP);
    if(v1&&!vr_resource_local_cpu_v2_quota_valid(out->owned[8])){
        READ(9,VR_LOCAL_CPU_V1_QUOTA,SMALL_CAP);
        READ(10,VR_LOCAL_CPU_V1_PERIOD,SMALL_CAP);
    }
#undef READ
    out->input=(vr_resource_local_input){out->owned[0],out->owned[1],out->owned[2],out->owned[3],
        out->owned[4],out->owned[5],out->owned[6],out->owned[7],out->owned[8],out->owned[9],out->owned[10],
        NULL,NULL,NULL,cores};
    return VR_LOCAL_COLLECT_OK;
fail:
    vr_resource_local_snapshot_clear(out);return r;
}
/* Legacy caller-owned ordinary directories are intentionally retained only
 * for synthetic fixtures. Keep original one open per v1 subdirectory and
 * no v1 lookup if v2 has a valid view/quota.
 */
typedef struct {
    int proc,cg,mem,cpu;bool mem_tried,cpu_tried;
    int64_t deadline;const atomic_bool *cancelled;
} legacy_context;
static vr_local_open_field legacy_open(void *arg,vr_local_field field){
    legacy_context *c=arg;int dir=-1;const char *name=NULL;
    switch(field){
    case VR_LOCAL_CPU_STAT:dir=c->proc;name="stat";break;
    case VR_LOCAL_MEMINFO:dir=c->proc;name="meminfo";break;
    case VR_LOCAL_LOADAVG:dir=c->proc;name="loadavg";break;
    case VR_LOCAL_MEM_V2_MAX:dir=c->cg;name="memory.max";break;
    case VR_LOCAL_MEM_V2_CURRENT:dir=c->cg;name="memory.current";break;
    case VR_LOCAL_CPU_V2_MAX:dir=c->cg;name="cpu.max";break;
    case VR_LOCAL_MEM_V1_MAX:case VR_LOCAL_MEM_V1_CURRENT:
        if(!c->mem_tried){
            c->mem_tried=true;c->mem=subdir(c->cg,"memory");
            if(check(c->deadline,c->cancelled)!=VR_LOCAL_COLLECT_OK)return (vr_local_open_field){.fd=-1};
        }
        dir=c->mem;name=field==VR_LOCAL_MEM_V1_MAX?"memory.limit_in_bytes":"memory.usage_in_bytes";break;
    case VR_LOCAL_CPU_V1_QUOTA:case VR_LOCAL_CPU_V1_PERIOD:
        if(!c->cpu_tried){
            c->cpu_tried=true;c->cpu=subdir(c->cg,"cpu");
            if(check(c->deadline,c->cancelled)!=VR_LOCAL_COLLECT_OK)return (vr_local_open_field){.fd=-1};
        }
        dir=c->cpu;name=field==VR_LOCAL_CPU_V1_QUOTA?"cpu.cfs_quota_us":"cpu.cfs_period_us";break;
    }
    int fd=dir>=0&&name?openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK):-1;
    return (vr_local_open_field){.fd=fd};
}
static void legacy_close(void *arg,vr_local_open_field field){(void)arg;close(field.fd);}
vr_resource_local_collect_result vr_resource_local_collect(int proc,int cg,uint64_t cores,int64_t deadline,
    const atomic_bool *cancelled,vr_resource_local_snapshot *out){
    if(!out)return VR_LOCAL_COLLECT_FAILED;
    *out=(vr_resource_local_snapshot){0};
    if((proc!=-1&&!directory(proc))||(cg!=-1&&!directory(cg)))return VR_LOCAL_COLLECT_FAILED;
    legacy_context c={.proc=proc,.cg=cg,.mem=-1,.cpu=-1,.deadline=deadline,.cancelled=cancelled};
    vr_resource_local_collect_result r=vr_resource_local_collect_core(legacy_open,legacy_close,&c,true,
        cores,deadline,cancelled,out);
    if(c.mem>=0)close(c.mem);
    if(c.cpu>=0)close(c.cpu);
    return r;
}
