#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_parallelism.h"
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static bool marker(int dir,const char *path){
    int fd=openat(dir,path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);if(fd<0)return false;
    char b[32];ssize_t n=read(fd,b,sizeof(b));close(fd);return n==14&&!memcmp(b,"synthetic-only",14U);
}
int main(int argc,char **argv){
    if(argc==2&&!strcmp(argv[1],"combine")){
        printf("%"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64"\n",
            vr_resource_parallelism_combine(true,8,16,3),vr_resource_parallelism_combine(true,8,16,0),
            vr_resource_parallelism_combine(true,0,16,3),vr_resource_parallelism_combine(false,8,16,3),
            vr_resource_parallelism_combine(false,0,-1,3),vr_resource_parallelism_combine(true,8,0,UINT64_MAX));return 0;
    }
    bool fd_fixture=argc==4&&!strcmp(argv[1],"fd-fixture");
    if(!fd_fixture&&argc!=2&&argc!=3)return 2;
    int proc=-1,cg=-1;
    if(fd_fixture){
        if(strncmp(argv[2],"/tmp/vr-parallelism-",20U))return 2;
        int root=open(argv[2],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        if(root<0)return 2;
        int parent=openat(root,"proc",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        if(parent>=0){proc=openat(parent,"self",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);close(parent);}
        cg=openat(root,"cg",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);close(root);
    }else{
        proc=open("/proc/self",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        cg=open("/sys/fs/cgroup",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    }
    if(proc<0||cg<0){if(proc>=0)close(proc);if(cg>=0)close(cg);return 2;}
    if(!marker(proc,".vr_parallelism_fixture")||!marker(cg,".vr_parallelism_fixture")){close(proc);close(cg);return 2;}
    vr_resource_parallelism_mount mount={0};size_t count=0;int extra=-1;
    const char *extra_path=fd_fixture?argv[3]:argc==3?argv[2]:NULL;
    if(extra_path&&*extra_path){
        if(strncmp(extra_path,"/tmp/vr-parallelism-",20U)){close(proc);close(cg);return 2;}
        extra=open(extra_path,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        if(extra<0||!marker(extra,".vr_parallelism_fixture")){if(extra>=0)close(extra);close(proc);close(cg);return 2;}
        mount=(vr_resource_parallelism_mount){extra_path,extra};count=1U;
    }
    uint64_t quota=vr_resource_parallelism_quota(proc,cg,&mount,count);
    uint64_t value=fd_fixture?vr_resource_parallelism_combine(true,4,0,quota):vr_resource_parallelism_estimate(proc,cg,&mount,count);
    printf("%"PRIu64" %"PRIu64"\n",value,quota);
    if(extra>=0)close(extra);
    close(proc);close(cg);return 0;
}
