#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_gpu_projection.h"
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static bool framed(unsigned char **bytes,size_t *n){
    unsigned char header[4];
    *bytes=NULL;*n=0;
    if(fread(header,1U,4U,stdin)!=4U)return false;
    uint32_t length=(uint32_t)header[0]<<24U|(uint32_t)header[1]<<16U|(uint32_t)header[2]<<8U|header[3];
    if(length==UINT32_MAX)return true;
    if(length>128U*1024U+1U)return false;
    *bytes=malloc(length?length:1U);if(!*bytes)return false;
    if(fread(*bytes,1U,length,stdin)!=length){free(*bytes);*bytes=NULL;return false;}
    *n=length;return true;
}
static int stream_test(void){
    size_t cap=512U*1024U+8192U,used=0;
    unsigned char *raw=malloc(cap);if(!raw)return 2;
    vr_resource_pmu_prefix state={0};
    for(;;){
        unsigned char hdr[4];size_t n=fread(hdr,1U,4U,stdin);
        if(!n&&feof(stdin))break;
        if(n!=4U){free(raw);return 2;}
        size_t len=(size_t)hdr[0]<<24U|(size_t)hdr[1]<<16U|(size_t)hdr[2]<<8U|hdr[3];
        if(!len||len>8192U||len>cap-used||fread(raw+used,1U,len,stdin)!=len){free(raw);return 2;}
        used+=len;char *body=NULL;
        vr_resource_pmu_result status=vr_resource_pmu_feed(&state,raw,used,&body);
        printf("%d",(int)status);
        if(body){printf(" %s",body);free(body);}
        putchar('\n');
        if(status!=VR_PMU_MORE)break;
    }
    free(raw);return 0;
}
static void *cancel_soon(void *arg){
    struct timespec delay={.tv_nsec=100000000L};(void)nanosleep(&delay,NULL);
    atomic_store((atomic_bool*)arg,true);return NULL;
}
static int sample_test(int argc,char **argv){
    if(argc!=5&&argc!=6)return 2;
    atomic_bool cancel=ATOMIC_VAR_INIT(false);pthread_t thread;
    bool timed=argc==6&&!strcmp(argv[5],"cancel");
    if(timed&&pthread_create(&thread,NULL,cancel_soon,&cancel))return 2;
    char *body=NULL;vr_resource_probe_result status=vr_resource_pmu_test_sample(argv[2],argv[3],argv[4],&cancel,&body);
    if(timed)pthread_join(thread,NULL);
    if(status==VR_PROBE_OK){if(!body)return 2;printf("OK %s\n",body);}
    else {if(body){free(body);return 2;}printf("ERR %d\n",(int)status);}
    free(body);return 0;
}
int main(int argc,char **argv){
    if(argc>1&&!strcmp(argv[1],"sample"))return sample_test(argc,argv);
    if(argc!=2)return 2;
    if(!strcmp(argv[1],"stream"))return stream_test();
    char *body=NULL;bool okay=false;
    if(!strcmp(argv[1],"nvidia")){
        unsigned char *gpu=NULL,*procs=NULL;size_t gn,pn;
        if(!framed(&gpu,&gn)||!framed(&procs,&pn)){free(gpu);free(procs);return 2;}
        static const unsigned char a[]="synthetic CUDA_ASR",b[]="synthetic Demucs MOSS",c[]="synthetic resident",d[]={'x',0xff,'m','o','s','s'};
        const vr_resource_role_specimen roles[]={{1,a,sizeof(a)-1U},{2,b,sizeof(b)-1U},{3,c,sizeof(c)-1U},{4,d,sizeof(d)}};
        okay=vr_resource_nvidia_project(gpu,gn,procs,pn,roles,sizeof(roles)/sizeof(roles[0]),&body);
        free(gpu);free(procs);
    }else if(!strcmp(argv[1],"intel")){
        size_t cap=512U*1024U+1U;unsigned char *raw=malloc(cap);if(!raw)return 2;
        size_t n=fread(raw,1U,cap,stdin);if(!ferror(stdin))okay=vr_resource_pmu_project(raw,n,&body);
        free(raw);
    }
    if(okay)puts(body);
    free(body);return okay?0:1;
}
