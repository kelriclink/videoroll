#define _GNU_SOURCE
#include "subtitle_asr_worker.h"
#include "render_admission.h"
#include "videoroll/crypto.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {vr_subtitle_execution *s;time_t end;} wait_context;
static bool keep_waiting(void *opaque,vr_error *e){
    wait_context *w=opaque;
    if(!vr_asr_guard(w->s,e))return false;
    struct timespec t;
    if(!clock_gettime(CLOCK_MONOTONIC,&t)&&t.tv_sec<w->end)return true;
    vr_error_set(e,VR_ERROR_LOCK_BUSY,"ASR GPU admission wait expired");return false;
}
/* Keep the model's slot until its process has been reaped. The CUDA bridge
 * takes the separate shared dubbing fence itself for each generation. */
static int resident_slot(wait_context *w,const char *device,bool cuda,vr_error *e){
    const char *root=w->s->config->storage_root;
    const char *base=getenv("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_LOCK");
    const char *value=getenv("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS");
    int slots=1;char path[PATH_MAX],key[17],fallback[PATH_MAX];
    if(!cuda){
        if(value&&*value&&strspn(value,"0123456789")==strlen(value)){
            unsigned long n=strtoul(value,NULL,10);
            if(n&&n<=255)slots=n>8?8:(int)n;
        }
        if(!base||!*base){
            if(snprintf(fallback,sizeof fallback,"%s/.local-inference-gpu.lock",root)>=(int)sizeof fallback)goto invalid;
            base=fallback;
        }
        unsigned char hash[32];
        if(*base!='/'||!vr_crypto_sha256((const unsigned char *)device,strlen(device),hash))goto invalid;
        for(int i=0;i<8;i++)snprintf(key+2*i,3,"%02x",hash[i]);
    }
    while(keep_waiting(w,e)){
        for(int i=0;i<slots;i++){
            int n=cuda?snprintf(path,sizeof path,"%s/.cuda-asr-resident.lock",root):
                snprintf(path,sizeof path,"%s.%s.slot-%d.lock",base,key,i);
            if(n<0||n>=(int)sizeof path)goto invalid;
            int fd=open(path,O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
            if(fd<0)goto invalid;
            struct stat st;
            if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_nlink!=1||st.st_uid!=geteuid()||(st.st_mode&077)){
                close(fd);goto invalid;
            }
            if(!flock(fd,LOCK_EX|LOCK_NB))return fd;
            int cause=errno;close(fd);
            if(cause!=EWOULDBLOCK&&cause!=EINTR)goto invalid;
        }
        usleep(200000);
    }
    return -1;
invalid:
    vr_error_set(e,VR_ERROR_INVALID_CONFIGURATION,"invalid ASR GPU slot lock");return -1;
}

bool vr_asr_admit(vr_subtitle_execution *s,const char *device,bool cuda,bool cold,int *slot,int *lane,vr_error *e){
    *slot=*lane=-1;
    if(!strcmp(device,"CPU"))return true;
    struct timespec start;
    if(clock_gettime(CLOCK_MONOTONIC,&start))return false;
    wait_context w={s,start.tv_sec+1800};
    const char *path=NULL;struct stat st;
    if(!cuda){
        if(strncmp(device,"GPU.",4)||!device[4]||strspn(device+4,"0123456789")!=strlen(device+4))goto invalid;
        char key[180];snprintf(key,sizeof key,"VIDEOROLL_V2_ASR_RENDER_DEVICE_GPU_%s",device+4);
        path=getenv(key);
        if(!path||!*path){
            if(strcmp(device,"GPU.0"))goto invalid;
            path=getenv("VIDEOROLL_V2_ASR_RENDER_DEVICE");
            if(!path||!*path)path=getenv("INTEL_GPU_RENDER_DEVICE");
        }
        if(path&&*path&&(*path!='/'||stat(path,&st)||!S_ISCHR(st.st_mode)))goto invalid;
    }
    if(cold&&(*slot=resident_slot(&w,device,cuda,e))<0)return false;
    if(path&&*path){
        const char *model=yyjson_get_str(yyjson_obj_get(s->profile.provider.local,"model_path"));
        const char *name=model?strrchr(model,'/'):NULL;
        *lane=vr_render_admit_asr(s->config->storage_root,st.st_rdev,s->lease.job_id,
            name&&strcasestr(name+1,"int8")!=NULL,keep_waiting,&w,e);
        if(*lane<0){if(*slot>=0)close(*slot);*slot=-1;return false;}
    }
    return true;
invalid:
    vr_error_set(e,VR_ERROR_INVALID_CONFIGURATION,"invalid OpenVINO GPU mapping");return false;
}
