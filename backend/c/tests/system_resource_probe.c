#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_probe.h"
#include "videoroll/crypto.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static void *cancel_soon(void *arg){
    struct timespec delay={.tv_nsec=100000000L};(void)nanosleep(&delay,NULL);
    atomic_store((atomic_bool*)arg,true);return NULL;
}
int main(int argc,char **argv){
    if(argc==2&&!strcmp(argv[1],"role")){
        unsigned char bytes[64U*1024U+1U];size_t n=fread(bytes,1U,sizeof(bytes),stdin);
        if(ferror(stdin)){vr_crypto_clear(bytes,sizeof(bytes));return 2;}
        puts(vr_resource_probe_role(bytes,n));vr_crypto_clear(bytes,sizeof(bytes));return 0;
    }
    if(argc!=5&&argc!=6)return 2;
    vr_resource_probe_kind kind;
    if(!strcmp(argv[3],"df"))kind=VR_PROBE_DF;
    else if(!strcmp(argv[3],"gpu"))kind=VR_PROBE_NVIDIA_GPU;
    else if(!strcmp(argv[3],"proc"))kind=VR_PROBE_NVIDIA_PROCESSES;
    else return 2;
    atomic_bool flag=ATOMIC_VAR_INIT(false);pthread_t thread;
    bool cancel=argc==6&&!strcmp(argv[5],"cancel");
    if(cancel&&pthread_create(&thread,NULL,cancel_soon,&flag))return 2;
    char *raw=NULL;size_t length=0;vr_resource_probe_result res=vr_resource_probe_test_run(argv[1],argv[2],kind,argv[4],&flag,&raw,&length);
    if(cancel)pthread_join(thread,NULL);
    if(res==VR_PROBE_OK){
        unsigned char digest[32];
        if(!vr_crypto_sha256((const unsigned char*)raw,length,digest)){free(raw);return 2;}
        printf("OK %zu ",length);for(size_t i=0;i<sizeof(digest);++i)printf("%02x",(unsigned int)digest[i]);
    }else{
        if(raw||length)return 2;
        printf("ERR %d",(int)res);
    }
    free(raw);return 0;
}
