#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_local_collect.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static void *cancel_soon(void *arg){
    struct timespec t={.tv_nsec=10000000L};(void)nanosleep(&t,NULL);atomic_store((atomic_bool*)arg,true);return NULL;
}
int main(int argc,char **argv){
    if(argc!=5||strncmp(argv[1],"/tmp/vr-local-collect-",22U))return 2;
    int root=open(argv[1],O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(root<0)return 2;
    int marker=openat(root,".vr_local_fixture",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    char text[32];ssize_t got=marker>=0?read(marker,text,sizeof(text)):-1;if(marker>=0)close(marker);
    if(got!=14||memcmp(text,"synthetic-only",14U)){close(root);return 2;}
    int proc=openat(root,"proc",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);bool proc_missing=proc<0&&errno==ENOENT;
    int cg=openat(root,"cg",O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);bool cg_missing=cg<0&&errno==ENOENT;
    close(root);if((proc<0&&!proc_missing)||(cg<0&&!cg_missing)){if(proc>=0)close(proc);if(cg>=0)close(cg);return 2;}
    atomic_bool cancel=ATOMIC_VAR_INIT(false);pthread_t thread;
    bool async=!strcmp(argv[4],"cancel");
    if(!strcmp(argv[4],"pre-cancel"))atomic_store(&cancel,true);
    if(async&&pthread_create(&thread,NULL,cancel_soon,&cancel)){close(proc);close(cg);return 2;}
    int64_t start=vr_resource_local_monotonic_ms();
    vr_resource_local_snapshot snap;
    vr_resource_local_collect_result r=vr_resource_local_collect(proc,cg,strtoull(argv[2],NULL,10),start+strtoll(argv[3],NULL,10),&cancel,&snap);
    int64_t elapsed=vr_resource_local_monotonic_ms()-start;
    if(async)pthread_join(thread,NULL);
    close(proc);close(cg);
    if(r==VR_LOCAL_COLLECT_OK){
        char *body=NULL;assert(vr_resource_local_json(&snap.input,&body));
        printf("{\"result\":%d,\"elapsed\":%lld,\"cpu_second\":%s,\"v1_mem\":%s,\"v1_cpu\":%s,\"view\":%s}",(int)r,(long long)elapsed,snap.input.cpu_end?"true":"false",snap.input.mem_v1_max?"true":"false",snap.input.cpu_v1_quota?"true":"false",body);free(body);
    }else{
        for(size_t i=0;i<11U;++i)assert(!snap.owned[i]);
        printf("{\"result\":%d,\"elapsed\":%lld}",(int)r,(long long)elapsed);
    }
    vr_resource_local_snapshot_clear(&snap);return 0;
}
