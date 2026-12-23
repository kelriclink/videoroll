#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_local_collect.h"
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
/* Fixed known file names only. Nonblocking regular read, cap+1 to detect
 * truncation rather than parse a prefix as valid. O_NONBLOCK is not a hard
 * deadline for arbitrary filesystem mounts; future live root FD trust
 * must restrict to kernel proc/cgroup FS (or approved local test mount).
 */
static vr_resource_local_collect_result read_field(int dir,const char *name,size_t cap,int64_t deadline,
    const atomic_bool *cancelled,char **out){
    *out=NULL;
    vr_resource_local_collect_result r=check(deadline,cancelled);
    if(r!=VR_LOCAL_COLLECT_OK||dir<0)return r;
    int fd=openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return check(deadline,cancelled);
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return check(deadline,cancelled);}
    char *s=malloc(cap+1U);if(!s){close(fd);return VR_LOCAL_COLLECT_FAILED;}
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
    close(fd);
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
vr_resource_local_collect_result vr_resource_local_collect(int proc,int cg,uint64_t cores,int64_t deadline,
    const atomic_bool *cancelled,vr_resource_local_snapshot *out){
    if(!out)return VR_LOCAL_COLLECT_FAILED;
    *out=(vr_resource_local_snapshot){0};
    int64_t now=vr_resource_local_monotonic_ms();
    if(now<0||deadline<0||(deadline>now&&deadline-now>MAX_BUDGET_MS)||(proc!=-1&&!directory(proc))||(cg!=-1&&!directory(cg)))return VR_LOCAL_COLLECT_FAILED;
    vr_resource_local_collect_result r=check(deadline,cancelled);
    if(r!=VR_LOCAL_COLLECT_OK)return r;
    int mem=-1,cpu=-1;
#define READ(index,fd,path,cap) do{r=read_field(fd,path,cap,deadline,cancelled,&out->owned[index]);if(r!=VR_LOCAL_COLLECT_OK)goto fail;}while(0)
    READ(0,proc,"stat",PROC_CAP);
    if(vr_resource_local_cpu_valid(out->owned[0])){
        r=cpu_delay(deadline,cancelled);if(r!=VR_LOCAL_COLLECT_OK)goto fail;
        READ(1,proc,"stat",PROC_CAP);
    }
    READ(2,proc,"meminfo",PROC_CAP);
    READ(3,proc,"loadavg",SMALL_CAP);
    READ(4,cg,"memory.max",SMALL_CAP);
    READ(5,cg,"memory.current",SMALL_CAP);
    if(!vr_resource_local_cgroup_v2_valid(out->owned[4],out->owned[5])){
        r=check(deadline,cancelled);if(r!=VR_LOCAL_COLLECT_OK)goto fail;
        mem=subdir(cg,"memory");
        READ(6,mem,"memory.limit_in_bytes",SMALL_CAP);
        READ(7,mem,"memory.usage_in_bytes",SMALL_CAP);
    }
    READ(8,cg,"cpu.max",SMALL_CAP);
    if(!vr_resource_local_cpu_v2_quota_valid(out->owned[8])){
        r=check(deadline,cancelled);if(r!=VR_LOCAL_COLLECT_OK)goto fail;
        cpu=subdir(cg,"cpu");
        READ(9,cpu,"cpu.cfs_quota_us",SMALL_CAP);
        READ(10,cpu,"cpu.cfs_period_us",SMALL_CAP);
    }
#undef READ
    if(mem>=0)close(mem);
    if(cpu>=0)close(cpu);
    out->input=(vr_resource_local_input){out->owned[0],out->owned[1],out->owned[2],out->owned[3],
        out->owned[4],out->owned[5],out->owned[6],out->owned[7],out->owned[8],out->owned[9],out->owned[10],
        NULL,NULL,NULL,cores};
    return VR_LOCAL_COLLECT_OK;
fail:
    if(mem>=0)close(mem);
    if(cpu>=0)close(cpu);
    vr_resource_local_snapshot_clear(out);return r;
}
