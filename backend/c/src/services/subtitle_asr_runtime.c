#define _GNU_SOURCE
#include "subtitle_asr_worker.h"
#include "subtitle_asr_paths.h"
#include "local_inference_transport.h"
#include "subtitle_asr_status.h"
#include "videoroll/subtitle_external.h"
#include "videoroll/local_asr_controller.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/file.h>
#include "vr_model_registry.h"
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* The subtitle worker is single-slot. Only this process has access to the
 * pipes. Keep VAD independent of the active model and its device lock. */
typedef struct {
    pid_t pid;
    int input,output,slot;
    char *identity;
    time_t expires,unload;
} session;
static session cuda_worker,ov_worker,vad_worker;
static const volatile sig_atomic_t *stopping;
static void status_update(yyjson_doc *metrics,bool force){
    vr_asr_status_publish(ov_worker.pid,cuda_worker.pid,vad_worker.pid,metrics,force);
}
void vr_asr_runtime_watch(const volatile sig_atomic_t *stop){stopping=stop;}
bool vr_asr_guard(void *ctx,vr_error *e){
    if(stopping&&*stopping){vr_error_set(e,VR_ERROR_LOCK_BUSY,"ASR worker stopping");return false;}
    status_update(NULL,false);
    return !ctx||vr_subtitle_guard(ctx,e);
}
static time_t monotonic(void){
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC,&now)?0:now.tv_sec;
}
static const char *setting(const char *key,const char *fallback){
    const char *v=getenv(key);
    return v&&*v?v:fallback;
}
static long seconds(const char *key,long fallback,long low,long high){
    const char *v=getenv(key);
    if(!v||!*v||strspn(v,"0123456789")!=strlen(v))return fallback;
    long n=strtol(v,NULL,10);
    return n<low?low:n>high?high:n;
}
long vr_asr_cuda_idle_seconds(void){return seconds("VIDEOROLL_V2_CUDA_ASR_IDLE_SECONDS",300,30,900);}
static void terminate(session *w){
    if(!w->pid)return;
    close(w->input);close(w->output);
    kill(-w->pid,SIGKILL);kill(w->pid,SIGKILL);
    while(waitpid(w->pid,NULL,0)<0&&errno==EINTR){}
    if(w->slot>=0)close(w->slot);
    free(w->identity);*w=(session){0};
}
void vr_asr_runtime_close(void){terminate(&cuda_worker);terminate(&ov_worker);terminate(&vad_worker);vr_asr_status_close();}

typedef struct {char *values[32];unsigned count;} child_env;
static bool add_env(child_env *env,const char *key,const char *value){
    if(!value)return true;
    char *pair;
    if(env->count>=31||asprintf(&pair,"%s=%s",key,value)<0)return false;
    env->values[env->count++]=pair;return true;
}
static bool environment(child_env *env,bool cuda,const char *storage){
    const char *inherit[]={"PATH","HOME","LANG","LC_ALL","CUDA_VISIBLE_DEVICES","ONEAPI_DEVICE_SELECTOR","ZE_AFFINITY_MASK"};
    for(size_t i=0;i<sizeof inherit/sizeof *inherit;i++)if(!add_env(env,inherit[i],getenv(inherit[i])))return false;
    if(!add_env(env,"HF_HUB_OFFLINE","1")||!add_env(env,"TRANSFORMERS_OFFLINE","1"))return false;
    char *libs=NULL;bool ok;
    if(cuda){
        const char *base=setting("VIDEOROLL_V2_CUDA_LIBRARY_ROOT","/DATA/youdub-runtime/venv/lib/python3.12/site-packages/nvidia");
        const char *root=setting("VIDEOROLL_V2_YOUDUB_RUNTIME",NULL);
        if(!root){
            /* Share the established fence when dubbing is installed. Standalone
             * ASR installations can use the worker's own storage directory. */
            root=setting("ASR_GPU_LOCK_ROOT","/DATA/videoroll-rust-youdub");
            if(access(root,F_OK)&&errno==ENOENT)root=storage;
        }
        const char *models=setting("SUBTITLE_WHISPER_MODEL_DIR","/models/whisper");
        bool overlap=vr_asr_overlap_enabled();
        char lock[PATH_MAX];
        if(*base!='/'||strchr(base,':')||*models!='/'||*root!='/'||
           snprintf(lock,sizeof lock,"%s/.videoroll-native-gpu.lock",root)>=(int)sizeof lock||
           asprintf(&libs,"%s/cublas/lib:%s/cudnn/lib:%s/cuda_runtime/lib:%s/nvjitlink/lib",base,base,base,base)<0)return false;
        ok=add_env(env,"VIDEOROLL_CUDA_ASR_MODEL_ROOT",models)&&add_env(env,"VIDEOROLL_CUDA_ASR_GPU_LOCK",lock)&&
            add_env(env,"VIDEOROLL_CUDA_ASR_OVERLAP",overlap?"1":"0")&&
            add_env(env,"VIDEOROLL_CUDA_ASR_ADAPTIVE",vr_asr_adaptive_enabled()?"1":"0")&&
            add_env(env,"OMP_NUM_THREADS","4")&&add_env(env,"OPENBLAS_NUM_THREADS","1")&&
            add_env(env,"PYTHONNOUSERSITE","1")&&add_env(env,"PYTHONDONTWRITEBYTECODE","1");
    }else{
        const char *root=setting("VIDEOROLL_V2_OPENVINO_RUNTIME","/opt/videoroll/runtime/openvino-2026.4.1");
        const char *silero=setting("VIDEOROLL_V2_SILERO_RUNTIME","/opt/videoroll/runtime/silero-v6-ort-1.30.0");
        if(*root!='/'||strchr(root,':')||*silero!='/'||asprintf(&libs,"%s/runtime/3rdparty/tbb/lib:%s/runtime/lib/intel64",root,root)<0)return false;
        ok=add_env(env,"OPENVINO_INSTALL_DIR",root)&&add_env(env,"VIDEOROLL_OPENVINO_RUNTIME",root)&&
            add_env(env,"VIDEOROLL_SILERO_RUNTIME",silero)&&
            add_env(env,"VIDEOROLL_OPENVINO_METRICS_BRIDGE",getenv("VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE"))&&
            add_env(env,"VIDEOROLL_OPENVINO_CACHE_DIR",getenv("VIDEOROLL_V2_LOCAL_INFERENCE_CACHE_DIR"));
    }
    ok=ok&&add_env(env,"LD_LIBRARY_PATH",libs);free(libs);return ok;
}
static bool launch(session *w,bool cuda,char *identity,int slot,const char *storage){
    static bool registered;
    if(!registered){if(atexit(vr_asr_runtime_close))return false;registered=true;}
    child_env env={0};
    const char *program=cuda?setting("VIDEOROLL_V2_CUDA_ASR_PYTHON","/DATA/videoroll-cuda-asr/venv/bin/python"):vr_asr_native_path();
    char *argv[]={(char *)program,cuda?"-u":"--serve",cuda?(char *)vr_asr_cuda_bridge():NULL,"--serve",NULL};
    int in[2]={-1,-1},out[2]={-1,-1};bool ok=false;
    if(*program!='/'||!environment(&env,cuda,storage)||pipe2(in,O_CLOEXEC)||pipe2(out,O_CLOEXEC)||in[0]<3||out[0]<3||
       fcntl(in[1],F_SETFL,O_NONBLOCK)||fcntl(out[0],F_SETFL,O_NONBLOCK))goto done;
    pid_t parent=getpid(),pid=_Fork();
    if(pid==0){
        sigset_t empty;sigemptyset(&empty);
        if(prctl(PR_SET_PDEATHSIG,SIGKILL,0L,0L,0L)||getppid()!=parent||prctl(PR_SET_NO_NEW_PRIVS,1L,0L,0L,0L)||
           setpgid(0,0)||dup2(in[0],0)<0||dup2(out[1],1)<0||close_range(3,~0U,0)||sigprocmask(SIG_SETMASK,&empty,NULL))_exit(127);
        execve(program,argv,env.values);_exit(127);
    }
    if(pid<0)goto done;
    (void)setpgid(pid,pid);
    *w=(session){.pid=pid,.identity=identity,.slot=slot,.input=in[1],.output=out[0]};
    ok=true;in[1]=out[0]=-1;
done:
    for(int i=0;i<2;i++){if(in[i]>=0)close(in[i]);if(out[i]>=0)close(out[i]);}
    for(unsigned i=0;i<env.count;i++)free(env.values[i]);
    return ok;
}

static bool transfer(vr_subtitle_execution *s,int fd,void *bytes,size_t size,bool sending,time_t limit,vr_error *e){
    char *p=bytes;
    while(size){
        if(!vr_asr_guard(s,e))return false;
        if(monotonic()>=limit){vr_error_set(e,VR_ERROR_UNAVAILABLE,"local ASR timed out");return false;}
        struct pollfd event={fd,sending?POLLOUT:POLLIN,0};
        int r=poll(&event,1,200);
        if(!r||(r<0&&errno==EINTR))continue;
        if(r<0)return false;
        ssize_t n=sending?vr_inference_pipe_write(fd,p,size):read(fd,p,size);
        if(n<0&&(errno==EINTR||errno==EAGAIN))continue;
        if(n<=0)return false;
        p+=n;size-=(size_t)n;
    }
    return true;
}
static yyjson_doc *exchange(session *w,vr_subtitle_execution *s,const char *raw,size_t n,int timeout,vr_error *e){
    time_t deadline=monotonic()+timeout;
    uint32_t header=htonl((uint32_t)n);char *body=NULL;
    yyjson_doc *reply=NULL,*out=NULL;
    if(!transfer(s,w->input,&header,4,true,deadline,e)||!transfer(s,w->input,(void *)raw,n,true,deadline,e)||
       !transfer(s,w->output,&header,4,false,deadline,e))goto done;
    n=ntohl(header);
    if(!n||n>VR_EXTERNAL_WHISPER_BODY_MAX||!(body=malloc(n))||!transfer(s,w->output,body,n,false,deadline,e))goto done;
    if(!vr_inference_depth_ok((const unsigned char *)body,n))goto done;
    reply=yyjson_read(body,n,0);
    yyjson_val *root=yyjson_doc_get_root(reply),*result=yyjson_obj_get(root,"result");
    if(!yyjson_is_true(yyjson_obj_get(root,"ok"))||!yyjson_is_obj(result)){
        const char *reason=yyjson_get_str(yyjson_obj_get(root,"error"));
        if(reason&&!strcmp(reason,"cuda_gpu_not_ready"))vr_error_set(e,VR_ERROR_UNAVAILABLE,"cuda_gpu_not_ready");
        goto done;
    }
    if(!s||vr_subtitle_check(s,true,e)){
        char *json=yyjson_val_write(result,0,&n);
        if(json)out=yyjson_read(json,n,0);
        free(json);
    }
done:
    free(body);yyjson_doc_free(reply);
    if(!out){
        terminate(w);
        if(e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"local ASR inference failed");
    }
    return out;
}
bool vr_asr_runtime_poll(void){
    time_t now=monotonic();
    session *workers[]={&cuda_worker,&ov_worker,&vad_worker};
    for(size_t i=0;i<3;i++){
        session *w=workers[i];
        if(!w->pid)continue;
        struct pollfd event={w->output,POLLIN,0};
        if(now>=w->expires||poll(&event,1,0)>0){terminate(w);status_update(NULL,true);continue;}
        if(w->unload&&now>=w->unload){
            const char cmd[]="{\"kind\":\"unload\"}";vr_error error={0};
            yyjson_doc *doc=exchange(w,NULL,cmd,sizeof(cmd)-1,12,&error);
            w->unload=yyjson_is_true(yyjson_obj_get(yyjson_doc_get_root(doc),"loaded"))?monotonic()+5:0;
            status_update(doc,true);
        }
    }
    status_update(NULL,false);
    return cuda_worker.pid||ov_worker.pid||vad_worker.pid;
}
static bool ov_device(const char *input,char device[129]){
    if(!input||strlen(input)>128)return false;
    while(isspace((unsigned char)*input))input++;
    size_t n=strlen(input);
    while(n&&isspace((unsigned char)input[n-1]))n--;
    for(size_t i=0;i<n;i++)device[i]=(char)toupper((unsigned char)input[i]);
    device[n]=0;
    if(!strcmp(device,"OPENVINO")||!strcmp(device,"OPENVINO:"))strcpy(device,"CPU");
    else if(!strncmp(device,"OPENVINO:",9))memmove(device,device+9,n-8);
    return *device!=0;
}
bool vr_asr_infer(vr_subtitle_execution *s,const char *path,vr_asr_operation operation,yyjson_doc **out,vr_error *e){
    *out=NULL;
    if(!vr_subtitle_check(s,true,e)||!vr_asr_guard(s,e))return false;
    vr_asr_runtime_poll();
    bool vad=operation!=VR_ASR_TRANSCRIBE;
    vr_external_whisper *p=&s->profile.provider;
    bool cuda=!vad&&p->backend==VR_ASR_CUDA;
    session *w=vad?&vad_worker:cuda?&cuda_worker:&ov_worker;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_mut_val *req=d?(vad?yyjson_mut_obj(d):yyjson_val_mut_copy(d,p->local)):NULL;
    char *raw=NULL,*identity=NULL,device[129]="CPU";size_t n=0;
    int slot=-1,lane=-1;bool tracked=false;yyjson_doc *metrics=NULL;
    if(!req||!yyjson_mut_obj_add_str(d,req,"audio",path))goto done;
    if(vad){
        yyjson_val *threshold=yyjson_obj_get(p->options,p->backend==VR_ASR_GROQ?"groq_vad_threshold":"vad_threshold");
        if(p->local)threshold=yyjson_obj_get(p->local,operation==VR_ASR_TIMING?"timing_vad_threshold":"vad_threshold");
        if(!yyjson_mut_obj_add_str(d,req,"kind","vad")||!yyjson_mut_obj_add_str(d,req,"device","CPU")||
           (operation==VR_ASR_TIMING&&!yyjson_mut_obj_add_str(d,req,"purpose","timing"))||
           !yyjson_mut_obj_add_real(d,req,"threshold",yyjson_is_num(threshold)?yyjson_get_num(threshold):0.5))goto done;
    }else{
        yyjson_mut_obj_remove_key(req,"model_registry_revision");
        if(!s->profile.local_identity||!yyjson_mut_obj_add_str(d,req,"language",p->language)||
           !yyjson_mut_obj_add_str(d,req,"job_id",s->lease.job_id))goto done;
        if(cuda)strcpy(device,"cuda");
        else if(!ov_device(yyjson_get_str(yyjson_obj_get(p->local,"device")),device)||
           !yyjson_mut_obj_put(req,yyjson_mut_str(d,"device"),yyjson_mut_str(d,device)))goto done;
    }
    yyjson_mut_doc_set_root(d,req);
    const char *program=cuda?setting("VIDEOROLL_V2_CUDA_ASR_PYTHON","/DATA/videoroll-cuda-asr/venv/bin/python"):vr_asr_native_path();
    if(asprintf(&identity,"%s\n%s\n%s\n%s\n%s",s->config->storage_root,program,
        cuda?vr_asr_cuda_bridge():setting("VIDEOROLL_V2_SILERO_RUNTIME",""),
        setting("VIDEOROLL_V2_OPENVINO_RUNTIME",""),vad?"vad":s->profile.local_identity)<0){identity=NULL;goto done;}
    if(w->pid&&strcmp(w->identity,identity))terminate(w);
    const char *key=!strcmp(device,"GPU")||!strcmp(device,"AUTO")?"GPU.0":device;
    if(!vad){
        tracked=true;vr_asr_status_begin(cuda,s->lease.job_id,p->local);status_update(NULL,true);
    }
    if(!vr_asr_admit(s,key,cuda,!w->pid,&slot,&lane,e)||!vr_subtitle_check(s,true,e))goto done;
    if(tracked&&vr_asr_status_running(cuda,p->local)&&
       !yyjson_mut_obj_put(req,yyjson_mut_str(d,"gpu_burst"),yyjson_mut_true(d)))goto done;
    raw=yyjson_mut_write(d,0,&n);
    if(!raw||n>256U*1024U)goto done;
    if(!w->pid){
        if(!launch(w,cuda,identity,slot,s->config->storage_root))goto done;
        identity=NULL;slot=-1;
    }
    status_update(NULL,true);
    *out=exchange(w,s,raw,n,vad?60:600,e);
    if(*out){
        long idle=seconds("VIDEOROLL_V2_LOCAL_INFERENCE_IDLE_SECONDS",300,1,600);
        if(vad)idle=60;
        else if(cuda){
            idle=vr_asr_cuda_idle_seconds();
            uint64_t unload=yyjson_get_uint(yyjson_obj_get(p->local,"idle_unload_seconds"));
            w->unload=unload?monotonic()+(time_t)(unload<15?15:unload):0;
        }else if(strcmp(device,"CPU"))idle=seconds("VIDEOROLL_V2_LOCAL_INFERENCE_GPU_IDLE_SECONDS",idle<30?idle:30,1,600);
        w->expires=monotonic()+idle;
        if(cuda){
            const char cmd[]="{\"kind\":\"status\"}";vr_error ignored={0};
            metrics=exchange(w,NULL,cmd,sizeof(cmd)-1,2,&ignored);
        }
    }
done:
    if(tracked)vr_asr_status_end(cuda,*out,s->stale||s->paused,e->code==VR_ERROR_LOCK_BUSY);
    status_update(metrics,true);
    if(slot>=0)close(slot);
    if(lane>=0)close(lane);
    free(raw);free(identity);yyjson_mut_doc_free(d);
    if(!*out&&e->code==VR_ERROR_NONE)vr_error_set(e,VR_ERROR_UNAVAILABLE,"local ASR runtime unavailable");
    return *out!=NULL;
}

bool vr_asr_is_local(const vr_external_whisper *p){return p->backend==VR_ASR_CUDA||p->backend==VR_ASR_OV;}

static char *model_path(const char *model,int *lease,vr_error *e){
    char root[PATH_MAX],name[PATH_MAX];
    if(!realpath(setting("SUBTITLE_WHISPER_MODEL_DIR","/models/whisper"),root)||!*model)return NULL;
    size_t n=strlen(root);
    if(model[0]=='/'){
        if(strlen(model)>=sizeof(name))return NULL;
        strcpy(name,model);
    }else{
        if(n+2>=sizeof(name))return NULL;
        memcpy(name,root,n);size_t k=n;name[k++]='/';
        for(;*model;model++){
            if(k+2>=sizeof(name))return NULL;
            if(*model=='/'||*model=='\\'){name[k++]='-';name[k++]='-';}else name[k++]=*model;
        }
        name[k]=0;
    }
    char *p=realpath(name,NULL);
    if(!p||strncmp(p,root,n)||p[n]!='/'){free(p);return NULL;}
    /* Lock the top-level installed model even for a nested absolute path.
     * Revalidate the name after locking: a publisher may already have swapped it. */
    char *suffix=strchr(p+n+1,'/');
    if(suffix)*suffix=0;
    int fd=open(p,O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    struct stat held,named;
    if(fd<0||flock(fd,LOCK_SH|LOCK_NB)||fstat(fd,&held)||lstat(p,&named)||
       held.st_dev!=named.st_dev||held.st_ino!=named.st_ino){
        if(fd>=0)close(fd);
        free(p);vr_error_set(e,VR_ERROR_LOCK_BUSY,"ASR model is changing");return NULL;
    }
    if(suffix)*suffix='/';
    *lease=fd;
    return p;
}

bool vr_asr_local_prepare(vr_subtitle_execution *s,int wav,const char *path,int *lease,vr_error *e){
    vr_external_subtitle_profile *a=&s->profile;
    vr_external_whisper *p=&a->provider;
    struct stat dir,file={0},audio;
    bool cuda=p->backend==VR_ASR_CUDA;
    const char *runtime=cuda?vr_asr_cuda_bridge():vr_asr_native_path();
    char sha[65];uint64_t bytes;
    a->model_path=model_path(p->model,lease,e);
    if(!a->model_path&&e->code==VR_ERROR_LOCK_BUSY)return false;
    if(!a->model_path||stat(a->model_path,&dir)||!S_ISDIR(dir.st_mode)||fstat(wav,&audio)||!S_ISREG(audio.st_mode)||*runtime!='/')goto invalid;
    struct stat executable;
    const char *program=cuda?setting("VIDEOROLL_V2_CUDA_ASR_PYTHON","/DATA/videoroll-cuda-asr/venv/bin/python"):runtime;
    if(program[0]!='/'||stat(program,&executable)||!S_ISREG(executable.st_mode)||access(program,X_OK)||
       stat(runtime,&executable)||!S_ISREG(executable.st_mode)||!executable.st_size)goto invalid;
    int fd=open(runtime,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)goto invalid;
    bool hashed=vr_storage_fd_sha256_controlled(fd,sha,&bytes,vr_subtitle_guard,s,e);
    close(fd);
    if(!hashed||!bytes)return false;
    char interpreter[65];
    if(cuda){
        fd=open(program,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
        if(fd<0)goto invalid;
        hashed=vr_storage_fd_sha256_controlled(fd,interpreter,&bytes,vr_subtitle_guard,s,e);
        close(fd);
        if(!hashed||!bytes)return false;
        int base=open(a->model_path,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
        if(base<0)goto invalid;
        struct stat config;
        bool ok=!fstatat(base,"config.json",&config,0)&&S_ISREG(config.st_mode)&&
            !fstatat(base,"model.bin",&file,0)&&S_ISREG(file.st_mode)&&file.st_size>0;
        close(base);if(!ok)goto invalid;
    }
    vr_local_asr_artifacts proof={.model_path=a->model_path,.audio_path=path,.job_id=s->lease.job_id,.language=p->language,
        .runtime_identity=cuda?interpreter:sha,.bridge_sha256=cuda?sha:NULL,.directory_dev=dir.st_dev,.directory_ino=dir.st_ino,
        .directory_mtime=dir.st_mtim.tv_sec,.directory_mtime_ns=dir.st_mtim.tv_nsec,.model_dev=file.st_dev,
        .model_ino=file.st_ino,.model_size=(uint64_t)file.st_size,.model_mtime=file.st_mtim.tv_sec,.model_mtime_ns=file.st_mtim.tv_nsec,
        .audio_dev=audio.st_dev,.audio_ino=audio.st_ino,.runtime_qualified=true,.model_qualified=true,.audio_qualified=true};
    int tree=open(a->model_path,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(tree<0)goto invalid;
    hashed=vr_model_revision(tree,false,vr_subtitle_guard,s,proof.content_sha256,e);
    close(tree);
    if(!hashed){if(e->code!=VR_ERROR_NONE)return false;goto invalid;}
    vr_local_asr_runtime rt={.compute_type=setting("SUBTITLE_WHISPER_COMPUTE_TYPE","int8"),
        .cpu_threads=strtol(setting("SUBTITLE_WHISPER_CPU_THREADS","0"),NULL,10),
        .num_workers=strtol(setting("SUBTITLE_WHISPER_NUM_WORKERS","1"),NULL,10)};
    vr_local_asr_plan *plan=NULL;
    if(!vr_local_asr_prepare(cuda?VR_LOCAL_ASR_CUDA:VR_LOCAL_ASR_OPENVINO,&proof,&rt,yyjson_doc_get_root(a->settings),
        p->options,600000,&plan,e))return false;
    size_t length=0;const char *raw=vr_local_asr_plan_request(plan,&length);
    yyjson_doc *request=yyjson_read(raw,length,0);
    free(a->local_identity);a->local_identity=strdup(vr_local_asr_plan_identity(plan));
    vr_local_asr_plan_free(plan);
    if(!a->local_identity){yyjson_doc_free(request);goto invalid;}
    yyjson_mut_doc *copy=request?yyjson_doc_mut_copy(request,NULL):NULL;
    yyjson_doc_free(request);
    if(!copy)goto invalid;
    yyjson_mut_val *obj=yyjson_mut_doc_get_root(copy);
    yyjson_mut_obj_remove_key(obj,"audio");yyjson_mut_obj_remove_key(obj,"language");yyjson_mut_obj_remove_key(obj,"job_id");
    yyjson_val *lang=yyjson_obj_get(yyjson_doc_get_root(a->settings),"default_language");
    /* Include the exact process-reuse identity in every local checkpoint,
     * including the legacy OpenVINO comparison. Never accept unversioned hits. */
    char revision[65];
    if(!vr_subtitle_hash(a->local_identity,strlen(a->local_identity),revision)||
       !yyjson_mut_obj_add_strcpy(copy,obj,"model_registry_revision",revision)||
       !yyjson_mut_obj_add_val(copy,obj,"default_language",lang?yyjson_val_mut_copy(copy,lang):yyjson_mut_null(copy))){
        yyjson_mut_doc_free(copy);goto invalid;
    }
    if(p->automatic)p->model=a->model_path;
    a->local=yyjson_mut_doc_imut_copy(copy,NULL);yyjson_mut_doc_free(copy);
    if(!a->local)goto invalid;
    p->local=yyjson_doc_get_root(a->local);
    return true;
invalid:
    vr_error_set(e,VR_ERROR_INVALID_CONFIGURATION,"ASR model or runtime is unavailable");return false;
}
