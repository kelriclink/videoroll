#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_local.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define CAP (512U*1024U)
static char *read_fixture(int dir,const char *name){
    int fd=openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return NULL;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return NULL;}
    char *s=malloc(CAP+2U);size_t n=0;
    if(!s){close(fd);return NULL;}
    while(n<=CAP){
        ssize_t count=read(fd,s+n,CAP+1U-n);
        if(count<0&&errno==EINTR)continue;
        if(count<0){free(s);close(fd);return NULL;}
        if(!count)break;
        n+=(size_t)count;
    }
    close(fd);
    if(n>CAP||memchr(s,0,n)){free(s);return NULL;}
    s[n]=0;return s;
}
int main(int argc,char **argv){
    if(argc!=4)return 2;
    /* Refuse the host paths unless the harness has installed a private
     * synthetic cgroup fixture and supplies its verified namespace ID. */
    char ns[128];ssize_t nslen=readlink("/proc/self/ns/mnt",ns,sizeof(ns)-1U);
    const char *expected=getenv("VR_RESOURCE_TEST_MOUNT_NS");
    if(nslen<=0||!expected)return 2;
    ns[nslen]=0;if(strcmp(ns,expected))return 2;
    int cg=open("/sys/fs/cgroup",O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW);
    if(cg<0)return 2;
    char *marker=read_fixture(cg,".vr_resource_fixture");
    bool fixture=marker&&!strcmp(marker,"synthetic-only");
    free(marker);
    if(!fixture){close(cg);return 2;}
    int proc=open("/proc",O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW);
    if(proc<0){close(cg);return 2;}
    int dir=open(argv[1],O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW);
    if(dir<0){close(proc);close(cg);return 2;}
    char *end=NULL;errno=0;unsigned long long cores=strtoull(argv[2],&end,10);
    if(errno||!end||*end){close(dir);close(proc);close(cg);return 2;}
    static const char *names[]={"cpu_start","cpu_end","meminfo","loadavg","mem_v2_max","mem_v2_current","mem_v1_max","mem_v1_current","cpu_v2_max","cpu_v1_quota","cpu_v1_period","df_root","df_media"};
    char *values[sizeof(names)/sizeof(names[0])];
    for(size_t i=0;i<sizeof(names)/sizeof(names[0]);++i)values[i]=NULL;
    values[0]=read_fixture(proc,"stat");values[1]=read_fixture(dir,names[1]);
    values[2]=read_fixture(proc,"meminfo");values[3]=read_fixture(proc,"loadavg");
    static const char *cg_names[]={"memory.max","memory.current","memory/memory.limit_in_bytes","memory/memory.usage_in_bytes",
        "cpu.max","cpu/cpu.cfs_quota_us","cpu/cpu.cfs_period_us"};
    for(size_t i=0;i<sizeof(cg_names)/sizeof(cg_names[0]);++i)values[i+4U]=read_fixture(cg,cg_names[i]);
    values[11]=read_fixture(dir,names[11]);values[12]=read_fixture(dir,names[12]);
    close(dir);close(proc);close(cg);
    vr_resource_local_input in={values[0],values[1],values[2],values[3],values[4],values[5],values[6],values[7],
        values[8],values[9],values[10],values[11],values[12],argv[3],(uint64_t)cores};
    char *body=NULL;bool okay=vr_resource_local_json(&in,&body);
    if(okay)puts(body);
    free(body);for(size_t i=0;i<sizeof(names)/sizeof(names[0]);++i)free(values[i]);
    return okay?0:1;
}
