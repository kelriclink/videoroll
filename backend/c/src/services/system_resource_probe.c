#define _GNU_SOURCE
#include "videoroll/system_resource_probe.h"
#include "videoroll/config.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <unicode/utf8.h>

#define CAP (128U*1024U)
#define PMU_CAP (512U*1024U)
#define PMU_CHUNK 8192U
#define DEADLINE_MS 2000LL
static bool stopped(const atomic_bool *flag){return flag&&atomic_load(flag);}
static int64_t now_ms(void){
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000L;
}
static bool utf8(const char *s,size_t n){
    if(n>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)n;){UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)n,cp);if(cp<0)return false;}
    return true;
}
/* Test-only admission: no host binary path and no PATH search. The harness
 * creates the marker in its private bind mount and verifies namespace differs
 * from parent. Future live executable trust policy must be reviewed separately. */
static bool test_fixture(const char *dir,const char *ns){
    if(!dir||strncmp(dir,"/tmp/vr-resource-probe-",23U)||!ns||strlen(dir)>4096U)return false;
    char actual[128];ssize_t n=readlink("/proc/self/ns/mnt",actual,sizeof(actual)-1U);
    if(n<=0)return false;
    actual[n]=0;if(strcmp(actual,ns))return false;
    int root=open(dir,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if(root<0)return false;
    int fd=openat(root,".vr_probe_fixture",O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
    close(root);if(fd<0)return false;
    struct stat st;char marker[32];ssize_t got=-1;
    if(!fstat(fd,&st)&&S_ISREG(st.st_mode))got=read(fd,marker,sizeof(marker));
    close(fd);
    return got==14&&!memcmp(marker,"synthetic-only",14U);
}
/* This supervisor is the sole waiter for its successful posix_spawn.
 * Observe exact child ownership without destructive wait; running and
 * ECHILD are distinct. Never signal an identity that is not proven ours.
 * Retaining a waitable zombie prevents numeric group-ID reuse. */
static int observe_child(pid_t child,siginfo_t *info){
    if(child<=1)return EINVAL;
    int rc;
    do {
        memset(info,0,sizeof(*info));
        rc=waitid(P_PID,(id_t)child,info,WEXITED|WNOHANG|WNOWAIT);
    }while(rc<0&&errno==EINTR);
    if(rc<0)return errno;
    return info->si_pid==0||info->si_pid==child?0:ECHILD;
}
static int reap_group(pid_t child){
    siginfo_t info;
    int cause=observe_child(child,&info);
    if(cause)return cause; /* ECHILD or unproven ownership: never signal. */
    /* Even a successful leader can have a descendant with closed stdout.
     * Signal group before the one destructive wait; direct fallback only
     * while the exact child is still proven running. */
    int group_result=kill(-child,SIGKILL);
    if(info.si_pid==0&&kill(child,SIGKILL)!=0&&errno!=ESRCH&&group_result!=0)
        return errno;
    int status;pid_t reaped;
    do{reaped=waitpid(child,&status,0);}while(reaped<0&&errno==EINTR);
    return reaped==child?0:reaped<0?errno:ECHILD;
}
static bool set_pipe_nonblocking(int fd){
    int flags=fcntl(fd,F_GETFL);return flags>=0&&fcntl(fd,F_SETFL,flags|O_NONBLOCK)==0;
}
/* Configurable absolute binaries retain the original root-owned, nonwritable
 * ancestor policy. No PATH search, symlinks or caller-supplied executable. */
static bool trusted_parent(const char *program){
    if(!program||program[0]!='/'||strlen(program)>4096U)return false;
    char path[4097];strcpy(path,program);
    for(char *p=path+1;;++p){
        if(*p!='/'&&*p)continue;
        if(!*p)break;
        *p=0;struct stat st;
        bool ok=!lstat(path,&st)&&S_ISDIR(st.st_mode)&&st.st_uid==0&&!(st.st_mode&0022U);
        *p='/';if(!ok)return false;
    }
    struct stat st;if(lstat("/",&st)||!S_ISDIR(st.st_mode)||st.st_uid!=0||(st.st_mode&0022U))return false;
    return true;
}
static vr_resource_probe_result probe_run(bool live,const char *dir,const char *ns,
    vr_resource_probe_kind kind,const char *path,const atomic_bool *cancelled,char **output,size_t *length,
    vr_resource_probe_stream_consumer consume,void *consumer_arg){
    if(!output||!length)return VR_PROBE_UNAVAILABLE;
    *output=NULL;*length=0;
    if(stopped(cancelled))return VR_PROBE_CANCELLED;
    if(!live&&!test_fixture(dir,ns))return VR_PROBE_UNAVAILABLE;
    struct sigaction current;
    if(sigaction(SIGCHLD,NULL,&current)||current.sa_handler!=SIG_DFL||
       (current.sa_flags&SA_NOCLDWAIT))return VR_PROBE_UNAVAILABLE;
    const char *name=NULL,*query=NULL;
    bool streaming=kind==VR_PROBE_INTEL_PMU;
    if(streaming!=!!consume)return VR_PROBE_UNAVAILABLE;
    char drm[4097U+4U];
    switch(kind){
    case VR_PROBE_DF:
        if(!path||strnlen(path,4097U)>4096U||!utf8(path,strlen(path)))return VR_PROBE_UNAVAILABLE;
        name="df";break;
    case VR_PROBE_NVIDIA_GPU:
        name="nvidia-smi";query="--query-gpu=index,name,memory.total,memory.used,memory.free,utilization.gpu,temperature.gpu,power.draw";break;
    case VR_PROBE_NVIDIA_PROCESSES:
        name="nvidia-smi";query="--query-compute-apps=pid,used_memory";break;
    case VR_PROBE_INTEL_PMU: {
        static const char prefix[]="/dev/dri/renderD";
        if(!path||strnlen(path,4097U)>4096U||strncmp(path,prefix,sizeof(prefix)-1U))return VR_PROBE_UNAVAILABLE;
        const char *suffix=path+sizeof(prefix)-1U;
        if(!*suffix||strspn(suffix,"0123456789")!=strlen(suffix))return VR_PROBE_UNAVAILABLE;
        if(snprintf(drm,sizeof(drm),"drm:%s",path)<0)return VR_PROBE_UNAVAILABLE;
        name="intel_gpu_top";break;
    }
    default:return VR_PROBE_UNAVAILABLE;
    }
    char *program=NULL;
    if(live){
        const char *selected=NULL;
        if(kind==VR_PROBE_NVIDIA_GPU||kind==VR_PROBE_NVIDIA_PROCESSES)selected=vr_config_nvidia_smi_path();
        else selected=getenv(kind==VR_PROBE_DF?"DF_PATH":"INTEL_GPU_TOP_PATH");
        if(!selected||!*selected)selected=kind==VR_PROBE_DF?"/usr/bin/df":"/usr/bin/intel_gpu_top";
        if(!trusted_parent(selected))return VR_PROBE_UNAVAILABLE;
        program=strdup(selected);
    }else if(asprintf(&program,"%s/%s",dir,name)<0)return VR_PROBE_UNAVAILABLE;
    if(!program)return VR_PROBE_UNAVAILABLE;
    struct stat st;
    if(lstat(program,&st)||!S_ISREG(st.st_mode)||(st.st_mode&0111)==0||
       (live&&(st.st_uid!=0||(st.st_mode&06022U)))){free(program);return VR_PROBE_UNAVAILABLE;}
    int pipefd[2];
    if(pipe2(pipefd,O_CLOEXEC)){free(program);return VR_PROBE_UNAVAILABLE;}
    /* dup actions assume standard descriptors exist; prevent collision. */
    if(pipefd[0]<3||pipefd[1]<3||!set_pipe_nonblocking(pipefd[0])){
        close(pipefd[0]);close(pipefd[1]);free(program);return VR_PROBE_UNAVAILABLE;
    }
    char *args_df[]={program,"-Pk","--",(char*)path,NULL};
    char *args_nv[]={program,(char*)query,"--format=csv,noheader,nounits",NULL};
    char *args_pmu[]={program,"-J","-s","200","-d",drm,"-o","-",NULL};
    char *env[]={"LC_ALL=C",NULL};
    posix_spawn_file_actions_t actions;posix_spawnattr_t attr;pid_t pid=0;
    bool actions_ok=false,attr_ok=false;
    int rc=posix_spawn_file_actions_init(&actions);actions_ok=rc==0;
    if(!rc)rc=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
    if(!rc)rc=posix_spawn_file_actions_adddup2(&actions,pipefd[1],STDOUT_FILENO);
    if(!rc)rc=posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0);
    if(!rc)rc=posix_spawn_file_actions_addclosefrom_np(&actions,3);
    if(!rc){rc=posix_spawnattr_init(&attr);attr_ok=rc==0;}
    if(!rc)rc=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP);
    if(!rc)rc=posix_spawnattr_setpgroup(&attr,0);
    int64_t begin=now_ms();
    if(!rc&&begin<0)rc=EINVAL;
    if(!rc)rc=posix_spawn(&pid,program,&actions,&attr,streaming?args_pmu:kind==VR_PROBE_DF?args_df:args_nv,env);
    if(attr_ok)posix_spawnattr_destroy(&attr);
    if(actions_ok)posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);free(program);
    if(rc||pid<=1){close(pipefd[0]);return VR_PROBE_UNAVAILABLE;}
    size_t cap=streaming?PMU_CAP:CAP;
    char *bytes=malloc(cap+(streaming?PMU_CHUNK:1U));size_t used=0;bool eof=false;
    vr_resource_probe_result result=VR_PROBE_UNAVAILABLE;
    if(!bytes)goto done;
    for(;;){
        if(stopped(cancelled)){result=VR_PROBE_CANCELLED;break;}
        int64_t now=now_ms();
        if(now<0||now-begin>=DEADLINE_MS){result=VR_PROBE_TIMEOUT;break;}
        if(!eof){
            ssize_t n=read(pipefd[0],bytes+used,streaming?PMU_CHUNK:cap+1U-used);
            if(n>0){
                used+=(size_t)n;
                if(used>cap){result=VR_PROBE_TOO_LARGE;break;}
                if(streaming){
                    vr_resource_probe_stream_step step=consume(consumer_arg,(const unsigned char*)bytes,used);
                    if(step==VR_PROBE_STREAM_DONE){result=VR_PROBE_OK;break;}
                    if(step!=VR_PROBE_STREAM_MORE)break;
                }
                continue;
            }
            if(!n){if(streaming)break;eof=true;}
            else if(errno==EINTR)continue;
            else if(errno!=EAGAIN&&errno!=EWOULDBLOCK)break;
        }
        if(eof){
            siginfo_t info;
            int cause=observe_child(pid,&info);
            if(cause){
                /* Ownership not proven; one failed wait must not become a
                 * later numeric PID/group signal. */
                pid=-1;
                result=VR_PROBE_UNAVAILABLE;
                break;
            }
            if(info.si_pid==pid){
                if(info.si_code==CLD_EXITED&&info.si_status==0)
                    result=utf8(bytes,used)?VR_PROBE_OK:VR_PROBE_BAD_UTF8;
                break;
            }
        }
        int delay=(int)(DEADLINE_MS-(now-begin));if(delay>20)delay=20;
        struct pollfd pfd={pipefd[0],POLLIN,0};
        int polled=poll(eof?NULL:&pfd,eof?0U:1U,delay);
        if(polled<0&&errno!=EINTR)break;
    }
done:
    close(pipefd[0]);
    if(pid<=1||reap_group(pid)!=0)result=VR_PROBE_UNAVAILABLE;
    if(result==VR_PROBE_OK&&!streaming){bytes[used]=0;*output=bytes;*length=used;}
    else free(bytes);
    return result;
}

vr_resource_probe_result vr_resource_probe_test_run(const char *dir,const char *ns,
    vr_resource_probe_kind kind,const char *path,const atomic_bool *cancelled,char **output,size_t *length){
    return probe_run(false,dir,ns,kind,path,cancelled,output,length,NULL,NULL);
}
vr_resource_probe_result vr_resource_probe_test_pmu_stream(const char *dir,const char *ns,
    const char *device,const atomic_bool *cancelled,vr_resource_probe_stream_consumer consume,void *arg){
    char *raw=NULL;size_t length=0;
    return probe_run(false,dir,ns,VR_PROBE_INTEL_PMU,device,cancelled,&raw,&length,consume,arg);
}
vr_resource_probe_result vr_resource_probe_live_run(vr_resource_probe_kind kind,const char *path,
    const atomic_bool *cancelled,char **output,size_t *length){
    return probe_run(true,NULL,NULL,kind,path,cancelled,output,length,NULL,NULL);
}
vr_resource_probe_result vr_resource_probe_live_pmu_stream(const char *device,const atomic_bool *cancelled,
    vr_resource_probe_stream_consumer consume,void *arg){
    char *raw=NULL;size_t length=0;
    return probe_run(true,NULL,NULL,VR_PROBE_INTEL_PMU,device,cancelled,&raw,&length,consume,arg);
}


static bool contains_ascii(const unsigned char *bytes,size_t length,const char *needle){
    size_t n=strlen(needle);if(n>length)return false;
    for(size_t i=0;i<=length-n;++i){
        size_t j=0;
        for(;j<n;++j){
            unsigned char c=bytes[i+j];
            if(c>='A'&&c<='Z')c=(unsigned char)(c+'a'-'A');
            if(c!=(unsigned char)needle[j])break;
        }
        if(j==n)return true;
    }
    return false;
}
const char *vr_resource_probe_role(const unsigned char *bytes,size_t length){
    /* All needles ASCII: invalid UTF-8 bytes cannot form an ASCII match.
     * Rust from_utf8_lossy replaces only invalid sequences; valid ASCII
     * bytes and embedded NUL separators remain unchanged. */
    if(!bytes||length>64U*1024U)return "GPU 计算进程";
    if(contains_ascii(bytes,length,"cuda_asr"))return "CUDA ASR";
    if(contains_ascii(bytes,length,"separate")||contains_ascii(bytes,length,"demucs"))return "Demucs";
    if(contains_ascii(bytes,length,"resident")||contains_ascii(bytes,length,"moss")||contains_ascii(bytes,length,"voxcpm"))return "TTS / 常驻进程";
    return "GPU 计算进程";
}
