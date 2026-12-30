#define _GNU_SOURCE
#include "subtitle_asr_status.h"
#include "subtitle_asr_paths.h"
#include "videoroll/subtitle_external.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

/* Publish only bounded counters and model names. The worker keeps the
 * published inode locked, so a crash cannot leave an apparently live PID. */
static int directory=-1,snapshot=-1;
static uint64_t boot,updated;
static yyjson_doc *cuda_info;
static struct {
    uint64_t started,finished,cooldown,requested,granted,fallback,other;
    unsigned attempts;
    bool active;
} burst;
typedef struct {
    char model[256],device[129],job[37];
    uint64_t queued,running,completed,failed,canceled,expired,last,total,wait,wait_total,finished;
} stats;
static stats pools[2];
static uint64_t milliseconds(void){
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static bool enabled(const char *key){const char *v=getenv(key);return v&&!strcmp(v,"1");}
bool vr_asr_overlap_enabled(void){
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    return enabled("VIDEOROLL_V2_CUDA_ASR_OVERLAP")&&enabled("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL")&&
        (!backend||strcmp(backend,"index-echo"));
}
bool vr_asr_adaptive_enabled(void){return vr_asr_overlap_enabled()&&enabled("VIDEOROLL_V2_CUDA_ASR_ADAPTIVE");}
static const char *field(yyjson_val *v,const char *name){
    const char *s=yyjson_get_str(yyjson_obj_get(v,name));return s?s:"";
}
void vr_asr_status_begin(bool cuda,const char *job,yyjson_val *local){
    stats *p=&pools[cuda];p->queued=milliseconds();
    const char *path=field(local,"model_path"),*file=strrchr(path,'/');
    snprintf(p->model,sizeof p->model,"%s",file?file+1:path);
    snprintf(p->device,sizeof p->device,"%s",field(local,"device"));
    snprintf(p->job,sizeof p->job,"%s",job);
}
static void cooldown(uint64_t now){burst.started=burst.attempts=0;burst.cooldown=now+20000;}
/* A single-slot worker can observe pressure via admission latency. Only
 * request a bounded priority burst on the supported FP16/beam-1 profile. */
bool vr_asr_status_running(bool cuda,yyjson_val *local){
    stats *p=&pools[cuda];uint64_t now=milliseconds();
    p->wait=now-p->queued;p->wait_total+=p->wait;p->queued=0;p->running=now;
    if(!cuda||!vr_asr_adaptive_enabled()||strcmp(p->model,"large-v3")||strcmp(field(local,"compute_type"),"float16")||
       yyjson_get_uint(yyjson_obj_get(local,"num_beams"))!=1||now<burst.cooldown)return false;
    if(burst.started&&now-burst.started>=15000){cooldown(now);return false;}
    if(now-burst.finished>=3000)burst.started=burst.attempts=0;
    if(p->wait<5000)return false;
    if(!burst.started)burst.started=now;
    burst.attempts++;burst.requested++;burst.active=true;return true;
}
void vr_asr_status_end(bool cuda,yyjson_doc *result,bool canceled,bool expired){
    stats *p=&pools[cuda];uint64_t now=milliseconds();
    if(p->queued){p->wait=now-p->queued;p->wait_total+=p->wait;p->queued=0;}
    if(p->running){p->last=now-p->running;p->running=0;p->finished=now;}
    if(result){p->completed++;p->total+=p->last;}
    else if(canceled)p->canceled++;
    else if(expired)p->expired++;
    else p->failed++;
    if(cuda&&burst.active){
        const char *mode=field(yyjson_doc_get_root(result),"gpu_admission");
        if(!strcmp(mode,"burst"))burst.granted++;
        else if(!strcmp(mode,"parallel_fallback"))burst.fallback++;
        else burst.other++;
        burst.active=false;burst.finished=now;
        if(burst.attempts>=4||now-burst.started>=15000)cooldown(now);
    }
}
static bool backend(yyjson_mut_doc *d,yyjson_mut_val *array,bool cuda,pid_t pid,uint64_t now){
    yyjson_mut_val *v=yyjson_mut_arr_add_obj(d,array);
    if(!v)return false;
    stats *p=&pools[cuda];
    const char *python=getenv("VIDEOROLL_V2_CUDA_ASR_PYTHON");
    bool configured=cuda?!access(python&&*python?python:"/DATA/videoroll-cuda-asr/venv/bin/python",X_OK)&&
        !access(vr_asr_cuda_bridge(),R_OK):vr_asr_openvino_installed();
    yyjson_mut_val *res=yyjson_mut_obj_add_arr(d,v,"residents"),*wait=yyjson_mut_obj_add_arr(d,v,"admission_waits");
    if(!res||!wait)return false;
    if(pid){
        yyjson_mut_val *r=yyjson_mut_arr_add_obj(d,res);
        if(!r||!yyjson_mut_obj_add_int(d,r,"pid",pid)||!yyjson_mut_obj_add_str(d,r,"model",p->model)||
           !yyjson_mut_obj_add_str(d,r,"kind","asr")||!yyjson_mut_obj_add_str(d,r,"device",p->device)||
           !yyjson_mut_obj_add_uint(d,r,"idle_seconds",p->running||!p->finished?0:(now-p->finished)/1000))return false;
    }
    if(p->queued){
        yyjson_mut_val *w=yyjson_mut_arr_add_obj(d,wait);
        if(!w||!yyjson_mut_obj_add_str(d,w,"job_id",p->job)||!yyjson_mut_obj_add_uint(d,w,"wait_ms",now-p->queued))return false;
    }
#define NUM(k,x) yyjson_mut_obj_add_uint(d,v,k,x)
    return yyjson_mut_obj_add_str(d,v,"engine",cuda?"cuda-whisper":"openvino")&&yyjson_mut_obj_add_bool(d,v,"configured",configured)&&
        yyjson_mut_obj_add_str(d,v,"last_model",p->model)&&yyjson_mut_obj_add_str(d,v,"last_device",p->device)&&
        NUM("queued",!!p->queued)&&NUM("running",!!p->running)&&NUM("max_concurrency",1)&&NUM("available_slots",!p->running)&&
        NUM("completed",p->completed)&&NUM("failed",p->failed)&&NUM("canceled",p->canceled)&&NUM("last_ms",p->last)&&
        NUM("mean_ms",p->completed?p->total/p->completed:0)&&NUM("admission_expired",p->expired)&&
        NUM("last_queue_wait_ms",p->wait)&&NUM("total_queue_wait_ms",p->wait_total);
#undef NUM
}
static void publish(const char *raw,size_t len){
    char tmp[64];snprintf(tmp,sizeof tmp,".asr-%ld.tmp",(long)getpid());
    int fd=openat(directory,tmp,O_WRONLY|O_CLOEXEC|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
    if(fd<0)return;
    if(!flock(fd,LOCK_EX|LOCK_NB)&&write(fd,raw,len)==(ssize_t)len&&!renameat(directory,tmp,directory,VR_ASR_STATUS_FILE)){
        if(snapshot>=0)close(snapshot);
        snapshot=fd;
    }else{unlinkat(directory,tmp,0);close(fd);}
}
void vr_asr_status_publish(pid_t ov,pid_t cuda,pid_t vad,yyjson_doc *metrics,bool force){
    if(!cuda||metrics){yyjson_doc_free(cuda_info);cuda_info=metrics;}
    uint64_t now=milliseconds();
    if(directory<0||(!force&&now-updated<1000))return;
    updated=now;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o=d?yyjson_mut_obj(d):NULL,*r=o?yyjson_mut_obj_add_obj(d,o,"result"):NULL;
    if(!r)goto done;
    yyjson_mut_val *a=yyjson_mut_obj_add_arr(d,r,"backends"),*b=yyjson_mut_obj_add_obj(d,r,"cuda_adaptive");
    yyjson_mut_val *c=cuda_info?yyjson_val_mut_copy(d,yyjson_doc_get_root(cuda_info)):yyjson_mut_obj(d);
    if(!a||!b||!c||!yyjson_mut_obj_add_bool(d,o,"ok",true)||!yyjson_mut_obj_add_str(d,r,"state","online")||
       !yyjson_mut_obj_add_str(d,r,"transport","pipe-framed-json")||!yyjson_mut_obj_add_int(d,r,"pid",getpid())||
       !yyjson_mut_obj_add_uint(d,r,"uptime_seconds",(now-boot)/1000)||!yyjson_mut_obj_add_uint(d,r,"max_inflight",1)||
       !yyjson_mut_obj_add_bool(d,r,"vad_resident",vad!=0)||!backend(d,a,false,ov,now)||!backend(d,a,true,cuda,now))goto done;
    if(!cuda_info&&(!yyjson_mut_obj_add_bool(d,c,"available",true)||!yyjson_mut_obj_add_bool(d,c,"resident",false)||
        !yyjson_mut_obj_add_bool(d,c,"loaded",false)))goto done;
    if(!yyjson_mut_obj_add_bool(d,c,"busy",pools[1].running!=0)||!yyjson_mut_obj_add_val(d,r,"cuda_runtime",c))goto done;
    yyjson_mut_val *overlap=yyjson_mut_obj_add_obj(d,r,"cuda_overlap");
    if(!overlap||!yyjson_mut_obj_add_int(d,r,"cuda_idle_seconds",vr_asr_cuda_idle_seconds())||
       !yyjson_mut_obj_add_bool(d,overlap,"enabled",vr_asr_overlap_enabled())||
       !yyjson_mut_obj_add_uint(d,overlap,"asr_mib",6144)||!yyjson_mut_obj_add_uint(d,overlap,"demucs_mib",8192)||
       !yyjson_mut_obj_add_uint(d,overlap,"voxcpm_mib",12288)||!yyjson_mut_obj_add_uint(d,overlap,"reserve_mib",4096)||
       !yyjson_mut_obj_add_bool(d,overlap,"allocator_enforced",false))goto done;
    yyjson_mut_obj_add_bool(d,b,"enabled",vr_asr_adaptive_enabled());
#define BURST(k,x) yyjson_mut_obj_add_uint(d,b,k,x)
    BURST("requested",burst.requested);BURST("granted",burst.granted);BURST("fallback",burst.fallback);BURST("other",burst.other);
    BURST("max_windows",4);BURST("budget_ms",15000);BURST("cooldown_ms",20000);BURST("drain_ms",2000);BURST("wait_threshold_ms",5000);
    BURST("group_attempts",burst.attempts);BURST("cooldown_remaining_ms",now<burst.cooldown?burst.cooldown-now:0);
#undef BURST
    yyjson_mut_doc_set_root(d,o);
    size_t len=0;char *raw=yyjson_mut_write(d,0,&len);
    if(raw&&len<=65536)publish(raw,len);
    free(raw);
done:
    yyjson_mut_doc_free(d);
}
void vr_asr_status_close(void){
    if(snapshot>=0)close(snapshot);
    if(directory>=0)close(directory);
    snapshot=directory=-1;yyjson_doc_free(cuda_info);cuda_info=NULL;
}
void vr_asr_runtime_start(const char *root){
    if(directory>=0)return;
    directory=open(root,O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    if(directory<0)return;
    boot=milliseconds();vr_asr_status_publish(0,0,0,NULL,true);
}
