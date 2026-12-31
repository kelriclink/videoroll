#define _GNU_SOURCE
#include "videoroll/terminal_youdub_bridge.h"
#include <yyjson.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OUTPUT_LIMIT (1024U*1024U)
#define HEARTBEAT_MS 5000LL
extern char **environ;

static int64_t now_ms(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))return -1;
    return (int64_t)t.tv_sec*1000LL+t.tv_nsec/1000000L;
}
static bool utf8(const char *s,size_t length){
    if(length>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)length;){
        UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)length,cp);
        if(cp<0)return false;
    }
    return true;
}
static int observe(pid_t child,siginfo_t *info){
    if(child<=1)return EINVAL;
    int rc;
    do{memset(info,0,sizeof(*info));rc=waitid(P_PID,(id_t)child,info,WEXITED|WNOHANG|WNOWAIT);}
    while(rc<0&&errno==EINTR);
    if(rc<0)return errno;
    return info->si_pid==0||info->si_pid==child?0:ECHILD;
}
/* The waitable leader pins the group ID until this supervisor reaps it. */
static bool reap(pid_t child){
    siginfo_t info;
    if(observe(child,&info))return false;
    bool group=kill(-child,SIGKILL)==0||errno==ESRCH;
    if(info.si_pid==0&&kill(child,SIGKILL)!=0&&errno!=ESRCH)return false;
    int status;pid_t result;
    do{result=waitpid(child,&status,0);}while(result<0&&errno==EINTR);
    return result==child&&group;
}
/* serde_json keeps the last value for duplicate object fields. */
static yyjson_val *last(yyjson_val *object,const char *name){
    yyjson_obj_iter iter;yyjson_obj_iter_init(object,&iter);
    yyjson_val *key,*result=NULL;size_t length=strlen(name);
    while((key=yyjson_obj_iter_next(&iter))){
        if(yyjson_get_len(key)==length&&!memcmp(yyjson_get_str(key),name,length))
            result=yyjson_obj_iter_get_val(key);
    }
    return result;
}
static vr_youdub_bridge_status parse(const char *data,size_t n,int code,vr_youdub_bridge_result *out){
    if(!utf8(data,n))return VR_YOUDUB_BRIDGE_UNKNOWN;
    size_t end=n;
    while(end){
        while(end&&(data[end-1]=='\n'||data[end-1]=='\r'))end--;
        size_t start=end;
        while(start&&data[start-1]!='\n')start--;
        int32_t left=(int32_t)start,right=(int32_t)end;
        while(left<right){
            int32_t next=left;UChar32 cp;
            U8_NEXT((const uint8_t*)data,next,right,cp);
            if(!u_isUWhiteSpace(cp))break;
            left=next;
        }
        while(right>left){
            int32_t prev=right;UChar32 cp;
            U8_PREV((const uint8_t*)data,left,prev,cp);
            if(!u_isUWhiteSpace(cp))break;
            right=prev;
        }
        yyjson_doc *doc=right>left?yyjson_read(data+left,(size_t)(right-left),0):NULL;
        yyjson_val *value=doc?yyjson_doc_get_root(doc):NULL;
        if(value&&yyjson_is_obj(value)){
            yyjson_val *eligible=last(value,"eligible");
            yyjson_val *dirs=last(value,"deleted_dirs");
            yyjson_val *bytes=last(value,"deleted_bytes");
            yyjson_val *status=last(value,"cleanup_status");
            vr_youdub_bridge_status result=VR_YOUDUB_BRIDGE_UNKNOWN;
            if(yyjson_is_bool(eligible)&&yyjson_is_uint(dirs)&&yyjson_is_uint(bytes)){
                out->eligible=yyjson_get_bool(eligible);
                out->deleted_dirs=yyjson_get_uint(dirs);
                out->deleted_bytes=yyjson_get_uint(bytes);
                bool empty=!out->deleted_dirs&&!out->deleted_bytes;
                if(!code&&!status){
                    if(out->eligible)result=VR_YOUDUB_BRIDGE_COMPLETED;
                    else if(empty)result=VR_YOUDUB_BRIDGE_NOT_ELIGIBLE;
                }else if(code==45&&out->eligible){
                    if(yyjson_equals_str(status,"partial"))result=VR_YOUDUB_BRIDGE_PARTIAL;
                    else if(empty&&yyjson_equals_str(status,"failed"))result=VR_YOUDUB_BRIDGE_FAILED;
                }
            }
            yyjson_doc_free(doc);return result;
        }
        yyjson_doc_free(doc);
        if(!start)break;
        end=start-1;
    }
    return VR_YOUDUB_BRIDGE_UNKNOWN;
}
static char **environment(const char *runtime,char **owned){
    *owned=NULL;
    size_t count=0;
    while(environ&&environ[count]){
        if(count>=65535U)return NULL;
        count++;
    }
    char **env=calloc(count+3U,sizeof(*env));
    if(!env)return NULL;
    if(asprintf(owned,"VIDEOROLL_YOUDUB_RUNTIME=%s",runtime)<0){free(env);*owned=NULL;return NULL;}
    size_t j=0;
    for(size_t i=0;i<count;i++)
        if(strncmp(environ[i],"VIDEOROLL_YOUDUB_RUNTIME=",sizeof("VIDEOROLL_YOUDUB_RUNTIME=")-1U)&&
           strncmp(environ[i],"VIDEOROLL_YOUDUB_STATUS_PROTOCOL=",sizeof("VIDEOROLL_YOUDUB_STATUS_PROTOCOL=")-1U))
            env[j++]=environ[i];
    env[j++]=*owned;env[j++]="VIDEOROLL_YOUDUB_STATUS_PROTOCOL=2";env[j]=NULL;
    return env;
}
vr_youdub_bridge_status vr_terminal_youdub_bridge(const vr_config *config,
    const vr_terminal_youdub_candidate *candidate,const atomic_bool *cancel,
    vr_youdub_bridge_guard guard,void *context,int timeout_ms,vr_youdub_bridge_result *out,vr_error *e){
    if(!out||!e)return VR_YOUDUB_BRIDGE_NOT_STARTED;
    memset(out,0,sizeof(*out));vr_error_clear(e);
    if(!config||!config->youdub_runtime||!config->youdub_python||!config->youdub_bridge||
       !vr_terminal_youdub_identity(candidate)||timeout_ms<1||timeout_ms>90000)
        return VR_YOUDUB_BRIDGE_NOT_STARTED;
    if(cancel&&atomic_load(cancel))return VR_YOUDUB_BRIDGE_CANCELLED;
    if(guard&&!guard(context,e))return VR_YOUDUB_BRIDGE_LEASE_LOST;
    struct sigaction action;
    if(sigaction(SIGCHLD,NULL,&action)||action.sa_handler!=SIG_DFL||(action.sa_flags&SA_NOCLDWAIT))
        return VR_YOUDUB_BRIDGE_NOT_STARTED;
    int pipefd[2];
    if(pipe2(pipefd,O_CLOEXEC))return VR_YOUDUB_BRIDGE_NOT_STARTED;
    int flags=fcntl(pipefd[0],F_GETFL);
    if(pipefd[0]<3||pipefd[1]<3||flags<0||fcntl(pipefd[0],F_SETFL,flags|O_NONBLOCK)){
        close(pipefd[0]);close(pipefd[1]);return VR_YOUDUB_BRIDGE_NOT_STARTED;
    }
    char *runtime_env=NULL;
    char **env=environment(config->youdub_runtime,&runtime_env);
    if(!env){close(pipefd[0]);close(pipefd[1]);return VR_YOUDUB_BRIDGE_NOT_STARTED;}
    char *args[]={(char*)config->youdub_python,(char*)config->youdub_bridge,
        "--cleanup-completed","--task-id",(char*)candidate->native,
        "--job-id",(char*)candidate->job,NULL};
    posix_spawn_file_actions_t actions;posix_spawnattr_t attr;
    bool actions_ok=false,attr_ok=false;pid_t pid=0;
    int rc=posix_spawn_file_actions_init(&actions);actions_ok=rc==0;
    if(!rc)rc=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
    if(!rc)rc=posix_spawn_file_actions_adddup2(&actions,pipefd[1],STDOUT_FILENO);
    if(!rc)rc=posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0);
    if(!rc)rc=posix_spawn_file_actions_addclosefrom_np(&actions,3);
    if(!rc){rc=posix_spawnattr_init(&attr);attr_ok=rc==0;}
    if(!rc)rc=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP);
    if(!rc)rc=posix_spawnattr_setpgroup(&attr,0);
    int64_t start=now_ms();
    if(!rc&&start<0)rc=EINVAL;
    char *bytes=rc?NULL:malloc(OUTPUT_LIMIT+1U);
    if(!rc&&!bytes)rc=ENOMEM;
    bool cancelled=cancel&&atomic_load(cancel);
    if(!rc&&cancelled)rc=ECANCELED;
    if(!rc)rc=posix_spawnp(&pid,config->youdub_python,&actions,&attr,args,env);
    if(attr_ok)posix_spawnattr_destroy(&attr);
    if(actions_ok)posix_spawn_file_actions_destroy(&actions);
    free(env);free(runtime_env);close(pipefd[1]);
    if(rc||pid<=1){
        close(pipefd[0]);free(bytes);
        return cancelled?VR_YOUDUB_BRIDGE_CANCELLED:VR_YOUDUB_BRIDGE_NOT_STARTED;
    }
    size_t used=0;bool eof=false;
    int64_t next_guard=start+HEARTBEAT_MS;
    vr_youdub_bridge_status result=VR_YOUDUB_BRIDGE_UNKNOWN;
    for(;;){
        if(cancel&&atomic_load(cancel)){result=VR_YOUDUB_BRIDGE_CANCELLED;break;}
        int64_t now=now_ms();
        if(now<0||now-start>=timeout_ms)break;
        if(guard&&now>=next_guard){
            if(!guard(context,e)){result=VR_YOUDUB_BRIDGE_LEASE_LOST;break;}
            next_guard=now+HEARTBEAT_MS;
            continue;
        }
        if(!eof){
            ssize_t got=read(pipefd[0],bytes+used,OUTPUT_LIMIT+1U-used);
            if(got>0){used+=(size_t)got;if(used>OUTPUT_LIMIT)break;continue;}
            if(got==0)eof=true;
            else if(errno==EINTR)continue;
            else if(errno!=EAGAIN&&errno!=EWOULDBLOCK)break;
        }
        if(eof){
            siginfo_t info;
            if(observe(pid,&info)){pid=-1;break;}
            if(info.si_pid==pid){
                if(info.si_code==CLD_EXITED)result=parse(bytes,used,info.si_status,out);
                break;
            }
        }
        int delay=(int)((int64_t)timeout_ms-(now-start));
        if(delay>50)delay=50;
        struct pollfd pfd={pipefd[0],POLLIN,0};
        if(poll(eof?NULL:&pfd,eof?0U:1U,delay)<0&&errno!=EINTR)break;
    }
    close(pipefd[0]);free(bytes);
    if(pid<=1||!reap(pid)){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"YouDub bridge process could not be safely reaped");
        result=VR_YOUDUB_BRIDGE_UNKNOWN;
    }
    if(result!=VR_YOUDUB_BRIDGE_COMPLETED&&result!=VR_YOUDUB_BRIDGE_PARTIAL)
        memset(out,0,sizeof(*out));
    return result;
}
