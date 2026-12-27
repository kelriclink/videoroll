#define _POSIX_C_SOURCE 200809L
#include "videoroll/terminal_youdub_bridge.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static void *cancel_later(void *p){
    struct timespec delay={.tv_sec=0,.tv_nsec=250000000L};
    nanosleep(&delay,NULL);
    atomic_store((atomic_bool*)p,true);
    return NULL;
}
static bool deny(void *p,vr_error *e){
    unsigned *remaining=p;
    if(*remaining){--*remaining;return true;}
    vr_error_set(e,VR_ERROR_CONFLICT,"fixture lost lease");return false;
}
int main(int argc,char **argv){
    if(argc!=8)return 2;
    vr_config config={.youdub_python=argv[1],.youdub_bridge=argv[2],.youdub_runtime=argv[3]};
    vr_terminal_youdub_candidate c={0};
    snprintf(c.task,sizeof(c.task),"a0000000-0000-4000-8000-000000000021");
    snprintf(c.job,sizeof(c.job),"c0000000-0000-4000-8000-000000000021");
    snprintf(c.flow,sizeof(c.flow),"%s",argv[4]);snprintf(c.native,sizeof(c.native),"%s",argv[5]);
    atomic_bool cancelled;atomic_init(&cancelled,false);pthread_t thread;bool started=false;
    if(!strcmp(argv[6],"cancel")){if(pthread_create(&thread,NULL,cancel_later,&cancelled))return 2;started=true;}
    vr_youdub_bridge_result result={0};vr_error e;vr_error_clear(&e);
    unsigned remaining=!strcmp(argv[6],"heartbeat")?1U:0U;
    vr_youdub_bridge_status status=vr_terminal_youdub_bridge(&config,&c,&cancelled,
        !strcmp(argv[6],"guard")||remaining?deny:NULL,&remaining,atoi(argv[7]),&result,&e);
    if(started)pthread_join(thread,NULL);
    printf("{\"status\":%d,\"eligible\":%s,\"dirs\":%llu,\"bytes\":%llu}\n",
        (int)status,result.eligible?"true":"false",(unsigned long long)result.deleted_dirs,
        (unsigned long long)result.deleted_bytes);
    return 0;
}
