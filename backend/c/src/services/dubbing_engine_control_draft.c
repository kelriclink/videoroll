#define _GNU_SOURCE
#include "videoroll/dubbing_engine_control_draft.h"
#include "videoroll/dubbing_settings_control_draft.h"
#include "videoroll/crypto.h"
#include <strings.h>
#include "videoroll/dubbing_status.h"
#include "videoroll/json.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <yyjson.h>

#define ENGINE_BODY_CAP (2U*1024U*1024U)
#define REV_CAP 256U
#define ECHO_GATE "dubbing.index_echo.control"
#define ECHO_UNIT "videoroll-index-echo.service"
#define SYSTEMCTL "/usr/bin/systemctl"

typedef struct {
    bool enabled,resident_set,resident,restart,model_set;
    /* Never pass a request string to a process or path builder. */
    enum {MODEL_NONE,MODEL_2B,MODEL_9B,MODEL_INVALID} model;
} engine_request;

static bool cancelled(const atomic_bool *flag) {return flag&&atomic_load(flag);}
static unsigned int reply(char **out,unsigned int code,const char *detail) {
    vr_json_document *doc=NULL;vr_error error;size_t n=0U;
    bool ok=vr_json_parse("{}",2U,128U,&doc,&error)&&
        vr_json_object_set_string(doc,"detail",detail,strlen(detail),&error)&&
        vr_json_write(doc,out,&n,&error);
    vr_json_document_free(doc);
    return ok?code:500U;
}
static bool depth_ok(const char *data,size_t n) {
    bool quoted=false,escaped=false;unsigned int depth=0;
    if(!data||!n||n>ENGINE_BODY_CAP)return false;
    for(size_t i=0;i<n;++i){
        char ch=data[i];
        if(quoted){if(escaped)escaped=false;else if(ch=='\\')escaped=true;else if(ch=='"')quoted=false;}
        else if(ch=='"')quoted=true;
        else if(ch=='{'||ch=='['){if(++depth>127U)return false;}
        else if(ch=='}'||ch==']'){if(!depth)return false;--depth;}
    }
    return !quoted&&!depth;
}
/* EngineControl has a required bool followed by three defaulted fields.
 * Serde accepts both the named object and positional struct sequence. */
static bool engine_field(engine_request *out,unsigned int i,yyjson_val *v){
    if(i==0U||i==2U){
        if(!yyjson_is_bool(v))return false;
        if(i==0U)out->enabled=yyjson_get_bool(v);else out->restart=yyjson_get_bool(v);
    }else if(i==1U){
        if(yyjson_is_null(v))return true;
        if(!yyjson_is_bool(v))return false;
        out->resident_set=true;out->resident=yyjson_get_bool(v);
    }else{
        if(yyjson_is_null(v))return true;
        if(!yyjson_is_str(v))return false;
        out->model_set=true;
        const char *s=yyjson_get_str(v);size_t len=yyjson_get_len(v);
        out->model=len==2U&&!memcmp(s,"2B",2)?MODEL_2B:
            len==2U&&!memcmp(s,"9B",2)?MODEL_9B:MODEL_INVALID;
    }
    return true;
}
static unsigned int parse_engine(const char *data,size_t n,engine_request *out) {
    memset(out,0,sizeof(*out));
    if(n>ENGINE_BODY_CAP)return 413U;
    if(!depth_ok(data,n))return 400U;
    yyjson_doc *doc=yyjson_read(data,n,YYJSON_READ_NUMBER_AS_RAW);
    if(!doc)return 400U;
    yyjson_val *root=yyjson_doc_get_root(doc);
    bool ok=false;
    if(yyjson_is_arr(root)){
        size_t count=yyjson_arr_size(root);
        ok=count>=1U&&count<=4U;
        for(size_t i=0;ok&&i<count;++i)ok=engine_field(out,(unsigned int)i,yyjson_arr_get(root,i));
    }else{
        yyjson_obj_iter it;yyjson_val *k;unsigned int seen=0U;ok=yyjson_obj_iter_init(root,&it);
        static const char *const names[]={"enabled","resident","restart","model"};
        while(ok&&(k=yyjson_obj_iter_next(&it))!=NULL){
            unsigned int i=0;
            for(;i<4U;++i)if(yyjson_get_len(k)==strlen(names[i])&&
                !memcmp(yyjson_get_str(k),names[i],yyjson_get_len(k)))break;
            if(i==4U)continue;
            if(seen&(1U<<i)){ok=false;break;}seen|=1U<<i;
            ok=engine_field(out,i,yyjson_obj_iter_get_val(k));
        }
        ok=ok&&(seen&1U);
    }
    yyjson_doc_free(doc);
    return ok?200U:422U;
}
static unsigned int engine_parse_response(unsigned int status,char **body,bool *plain_error){
    *plain_error=true;
    *body=strdup(status==413U?"Failed to buffer the request body: length limit exceeded":
       status==400U?"Failed to parse the request body as JSON":"Failed to deserialize the JSON body into the target type");
    return *body?status:500U;
}
/* Actual API pre-effect logic only. Native configure_native always calls
 * start_resident/stop_resident and Echo always invokes systemctl, so even a
 * valid disable/nonresident body cannot be reported as locally committed
 * without a qualified operator. This function has no path/DB/process API. */
unsigned int vr_dubbing_engine_control_preflight(const char *data,size_t n,
        const atomic_bool *cancel,char **body,bool *plain_error){
    if(!body||!plain_error)return 500U;
    *body=NULL;*plain_error=false;
    if(cancelled(cancel))return reply(body,503U,"service temporarily unavailable");
    engine_request req;
    unsigned int status=parse_engine(data,n,&req);
    if(status!=200U)return engine_parse_response(status,body,plain_error);
    if(cancelled(cancel))return reply(body,503U,"service temporarily unavailable");
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if(backend&&!strcmp(backend,"index-echo")){
        if(req.resident_set||((req.restart||req.model_set)&&!req.enabled))
            return reply(body,400U,"invalid input: invalid Index-Echo service control");
    }else if(req.model_set){
        return reply(body,400U,"invalid input: model selection requires Index-Echo");
    }
    return reply(body,501U,"C native dubbing engine control is not enabled");
}
static bool secure_meta(const struct stat *s,bool directory){
    return (directory?S_ISDIR(s->st_mode):S_ISREG(s->st_mode)) &&
        (s->st_uid==0||s->st_uid==geteuid()) && !(s->st_mode&0022U);
}
/* Descend from a trusted root using pinned directory descriptors. Reject
 * symlinks, writable ancestors, lexical aliases and untrusted ownership.
 * This is deliberately stricter than the old native path helpers. */
static int trusted_dir(const char *path,bool create){
    size_t len=path?strlen(path):0U;
    if(len<2U||len>=PATH_MAX||path[0]!='/'||path[len-1]=='/'){errno=EINVAL;return -1;}
    int fd=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC);struct stat st;
    if(fd<0)return -1;
    if(fstat(fd,&st)||!secure_meta(&st,true)){close(fd);errno=EPERM;return -1;}
    const char *p=path+1;
    while(*p){
        size_t n=strcspn(p,"/");char part[NAME_MAX+1];
        if(!n||n>NAME_MAX||(n==1U&&p[0]=='.')||(n==2U&&!memcmp(p,"..",2))){
            close(fd);errno=EINVAL;return -1;
        }
        memcpy(part,p,n);part[n]=0;
        int next=openat(fd,part,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if(next<0&&errno==ENOENT&&create){
            if(mkdirat(fd,part,0750)!=0&&errno!=EEXIST){int e=errno;close(fd);errno=e;return -1;}
            next=openat(fd,part,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        }
        if(next<0){int e=errno;close(fd);errno=e;return -1;}
        if(fstat(next,&st)||!secure_meta(&st,true)){close(next);close(fd);errno=EPERM;return -1;}
        close(fd);fd=next;p+=n;if(*p)++p;
    }
    return fd;
}
static bool trusted_entry(const char *path,bool directory,bool executable){
    if(!path||path[0]!='/'||strlen(path)>=PATH_MAX)return false;
    if(directory){int fd=trusted_dir(path,false);if(fd<0)return false;close(fd);return true;}
    const char *leaf=strrchr(path,'/');
    if(!leaf||leaf==path||!leaf[1]||!strcmp(leaf+1,".")||!strcmp(leaf+1,".."))return false;
    char parent[PATH_MAX];size_t n=(size_t)(leaf-path);
    memcpy(parent,path,n);parent[n]=0;
    int fd=trusted_dir(parent,false);if(fd<0)return false;
    struct stat st;
    bool ok=fstatat(fd,leaf+1,&st,AT_SYMLINK_NOFOLLOW)==0&&secure_meta(&st,false)&&
         (!executable||(st.st_mode&0111U));
    close(fd);return ok;
}
static bool same_runtime(const char *path,int fd){
    struct stat a,b;int current=trusted_dir(path,false);
    if(current<0)return false;
    bool ok=fstat(fd,&a)==0&&fstat(current,&b)==0&&a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
    close(current);return ok;
}
static bool same_lock(int dir,int lock){
    struct stat a,b;
    return fstat(lock,&a)==0&&fstatat(dir,".videoroll-index-echo-control.lock",&b,AT_SYMLINK_NOFOLLOW)==0&&
        secure_meta(&a,false)&&secure_meta(&b,false)&&a.st_nlink==1&&b.st_nlink==1&&
        a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
}
static bool unicode_trim(const char *s,size_t n,size_t *start,size_t *end){
    if(n>REV_CAP||memchr(s,0,n))return false;
    int32_t i=0;*start=n;*end=0;
    while(i<(int32_t)n){
        int32_t at=i;UChar32 cp;U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if(cp<0)return false;
        if(!u_isUWhiteSpace(cp)){if(*start==n)*start=(size_t)at;*end=(size_t)i;}
    }
    if(*start==n)*end=n;
    return true;
}
static const char *model_revision(int model){
    return model==MODEL_2B?"b06ca93bc5643fbf98b6d4cd3e63e67cf403eeea":
        model==MODEL_9B?"71baf9657268d85049409c857c4a977196ec8bfd":NULL;
}
static bool selected_revision(int runtime,char out[REV_CAP+1]){
    int current=runtime>=0?openat(runtime,"model-selection",O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC):-1;
    if(current<0){
        if(runtime>=0&&errno!=ENOENT)return false;
        const char *value=getenv("VIDEOROLL_V2_INDEX_ECHO_MODEL_REVISION");
        size_t n=value?strlen(value):0U,s,e;
        if(!value||!unicode_trim(value,n,&s,&e)||s==e)return false;
        memcpy(out,value,n+1U);return true;
    }
    struct stat st;char data[REV_CAP+1];size_t n=0U;bool ok=fstat(current,&st)==0&&secure_meta(&st,false)&&st.st_nlink==1;
    while(ok&&n<sizeof(data)){
        ssize_t got=read(current,data+n,sizeof(data)-n);
        if(got<0&&errno==EINTR)continue;
        if(got<0){ok=false;break;}
        if(!got)break;
        n+=(size_t)got;
    }
    close(current);size_t s,e;
    if(!ok||n>REV_CAP||!unicode_trim(data,n,&s,&e)||e-s!=2U)return false;
    const char *rev=!memcmp(data+s,"2B",2)?model_revision(MODEL_2B):
        !memcmp(data+s,"9B",2)?model_revision(MODEL_9B):NULL;
    if(!rev)return false;
    (void)snprintf(out,REV_CAP+1,"%s",rev);return true;
}
static bool echo_installed(const char *runtime){
    if(!trusted_entry(getenv("VIDEOROLL_V2_INDEX_ECHO_PYTHON"),false,true)||
       !trusted_entry(getenv("VIDEOROLL_V2_INDEX_ECHO_SCRIPT"),false,false)||
       !trusted_entry(getenv("VIDEOROLL_V2_INDEX_ECHO_UPSTREAM"),true,false))return false;
    int fd=trusted_dir(runtime,false);
    if(fd<0&&errno!=ENOENT)return false;
    char rev[REV_CAP+1];bool ok=selected_revision(fd,rev);
    if(fd>=0)close(fd);
    return ok;
}
static bool export_installed(int model){
    const char *path=model==MODEL_2B?"/4t/ai-models/Index-Echo-S2ST-2B":
        model==MODEL_9B?"/4t/ai-models/Index-Echo-S2ST-9B":NULL;
    if(!path)return false;
    int fd=trusted_dir(path,false);if(fd<0)return false;
    static const char *const files[]={"modeling_dubbing.py","config.json","SHA256SUMS.txt"};
    static const char *const dirs[]={"stlm_llm","stlm_ckpt","cosyvoice3"};
    struct stat st;bool ok=true;
    for(size_t i=0;i<(model==MODEL_9B?3U:2U)&&ok;++i)
        ok=fstatat(fd,files[i],&st,AT_SYMLINK_NOFOLLOW)==0&&secure_meta(&st,false);
    for(size_t i=0;i<3U&&ok;++i)
        ok=fstatat(fd,dirs[i],&st,AT_SYMLINK_NOFOLLOW)==0&&secure_meta(&st,true);
    close(fd);return ok;
}
static bool tx_command(vr_db_transaction *tx,const char *sql,int count,const char *const *params,vr_error *error){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,count,params,&r,error);
    vr_db_result_free(r);return ok;
}
static bool tx_count(vr_db_transaction *tx,const char *sql,int count,const char *const *params,
                     bool *positive,vr_error *error){
    vr_db_result *r=NULL;
    if(!vr_db_transaction_query(tx,sql,count,params,&r,error))return false;
    const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    bool ok=v&&*v;*positive=false;
    for(const char *p=ok?v:"";*p;++p){if(*p<'0'||*p>'9'){ok=false;break;}if(*p!='0')*positive=true;}
    vr_db_result_free(r);return ok;
}
/* Persist the closed admission gate before any process action; a canceled/
 * interrupted request must never resume jobs against uncertain residency. */
static unsigned int pause_gate(vr_db_pool *db,const engine_request *request,bool switching,
                                const atomic_bool *cancel){
    static const char active_sql[]="SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND (j.state='awaiting' OR (j.state IN ('running','processing') AND j.lease_until>now()) OR (w.state IN ('running','paused') AND w.generation=j.generation AND j.state IN ('running','processing')))";
    static const char claimed_sql[]="SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND (j.state='awaiting' OR (j.state='running' AND j.lease_until>now()) OR (w.state IN ('running','paused') AND w.generation=j.generation AND (j.state='running' OR ($1::boolean AND j.state='pending' AND j.attempts>0))))";
    vr_db_transaction *tx=NULL;vr_error e;bool active=false,claimed=false;unsigned int status=500U;
    if(cancelled(cancel)||!vr_db_transaction_begin(db,&tx,&e)||
       !tx_command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&e)||
       !tx_command(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&e)||
       cancelled(cancel)||!tx_count(tx,active_sql,0,NULL,&active,&e)||
       !tx_count(tx,claimed_sql,1,(const char *const[]){switching?"true":"false"},&claimed,&e))goto done;
    if((!request->enabled||request->restart||switching)&&(active||claimed)){status=409U;goto done;}
    if(cancelled(cancel)||!tx_command(tx,
        "INSERT INTO app_settings(key,value_json,version) VALUES('" ECHO_GATE "','{\"state\":\"paused\"}'::jsonb,1) ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",
        0,NULL,&e)||cancelled(cancel))goto done;
    if(!vr_db_transaction_commit(tx,&e)){tx=NULL;goto done;}tx=NULL;
    status=200U;
done:
    if(tx)vr_db_transaction_rollback(tx);
    return status;
}
static bool starting_gate(vr_db_pool *db,const atomic_bool *cancel){
    vr_db_transaction *tx=NULL;vr_error e;vr_db_result *r=NULL;unsigned long rows=0;
    if(cancelled(cancel)||!vr_db_transaction_begin(db,&tx,&e)||
       !tx_command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&e)||
       !vr_db_transaction_query(tx,
        "UPDATE app_settings SET value_json=jsonb_build_object('state','starting','generation',gen_random_uuid()),updated_at=now() WHERE key='" ECHO_GATE "' AND value_json='{\"state\":\"paused\"}'::jsonb",
        0,NULL,&r,&e)||!vr_db_result_affected_rows(r,&rows)||rows!=1UL||cancelled(cancel)){
        vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return false;
    }
    vr_db_result_free(r);return vr_db_transaction_commit(tx,&e);
}
static bool random_bytes(unsigned char *p,size_t n){
    while(n){ssize_t r=getrandom(p,n,GRND_NONBLOCK);if(r<0&&errno==EINTR)continue;if(r<=0)return false;p+=(size_t)r;n-=(size_t)r;}
    return true;
}
static bool atomic_selection(int dir,int model){
    const char *value=model==MODEL_2B?"2B":model==MODEL_9B?"9B":NULL;
    unsigned char random[16];char name[64];
    if(!value||!random_bytes(random,sizeof(random)))return false;
    static const char hex[]="0123456789abcdef";
    memcpy(name,".model-selection-",17U);
    for(size_t i=0;i<16U;++i){name[17U+2U*i]=hex[random[i]>>4];name[18U+2U*i]=hex[random[i]&15U];}
    name[49]=0;
    int fd=openat(dir,name,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return false;
    struct stat own,now;bool identified=fstat(fd,&own)==0&&secure_meta(&own,false)&&own.st_nlink==1;
    size_t off=0U;bool ok=identified;
    while(ok&&off<2U){ssize_t k=write(fd,value+off,2U-off);if(k<0&&errno==EINTR)continue;if(k<=0)ok=false;else off+=(size_t)k;}
    if(ok)ok=fsync(fd)==0;
    if(close(fd)!=0)ok=false;
    if(ok)ok=fstatat(dir,name,&now,AT_SYMLINK_NOFOLLOW)==0&&now.st_dev==own.st_dev&&now.st_ino==own.st_ino;
    bool renamed=ok&&renameat(dir,name,dir,"model-selection")==0;
    if(renamed)return fsync(dir)==0;
    if(identified&&fstatat(dir,name,&now,AT_SYMLINK_NOFOLLOW)==0&&now.st_dev==own.st_dev&&now.st_ino==own.st_ino)
        (void)unlinkat(dir,name,0);
    return false;
}
static int64_t ms_now(void){
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC,&ts)==0?(int64_t)ts.tv_sec*1000LL+ts.tv_nsec/1000000LL:-1;
}
/* No request-derived argv, environment, unit or executable. The only
 * potential real process action in this file; not wired to any HTTP route.
 * Use an owned, unreaped child only. Never signal a service/host PID. */
static bool service_verb(bool start,const atomic_bool *cancel){
    struct stat executable;
    if(cancelled(cancel)||!trusted_entry(SYSTEMCTL,false,true)||
       lstat(SYSTEMCTL,&executable)!=0||executable.st_uid!=0||
       !S_ISREG(executable.st_mode)||(executable.st_mode&0022U))return false;
    struct sigaction action;
    if(sigaction(SIGCHLD,NULL,&action)||action.sa_handler!=SIG_DFL||(action.sa_flags&SA_NOCLDWAIT))return false;
    int64_t now=ms_now();if(now<0)return false;int64_t deadline=now+100000LL;
    int null=open("/dev/null",O_RDWR|O_CLOEXEC);if(null<0)return false;
    if(null<3){int newfd=fcntl(null,F_DUPFD_CLOEXEC,3);close(null);if(newfd<0)return false;null=newfd;}
    char *const start_argv[]={(char*)SYSTEMCTL,(char*)"--no-ask-password",(char*)"--no-block",(char*)"start",(char*)ECHO_UNIT,NULL};
    char *const stop_argv[]={(char*)SYSTEMCTL,(char*)"--no-ask-password",(char*)"stop",(char*)ECHO_UNIT,NULL};
    char *const envp[]={NULL};pid_t parent=getpid();
    pid_t pid=_Fork();
    if(pid==0){
        if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent||
           dup2(null,0)<0||dup2(null,1)<0||dup2(null,2)<0||close_range(3U,UINT_MAX,0)!=0)_exit(126);
        execve(SYSTEMCTL,start?start_argv:stop_argv,envp);_exit(127);
    }
    close(null);if(pid<0)return false;
    int status=0;
    for(;;){
        pid_t r;do r=waitpid(pid,&status,WNOHANG);while(r<0&&errno==EINTR);
        if(r==pid)return WIFEXITED(status)&&WEXITSTATUS(status)==0&&!cancelled(cancel);
        if(r<0)return false; /* ownership uncertain; never signal */
        now=ms_now();
        if(cancelled(cancel)||now<0||now>=deadline){
            /* Sole waitpid owner, PID cannot be reused while unreaped. */
            (void)kill(pid,SIGKILL);
            do r=waitpid(pid,&status,0);while(r<0&&errno==EINTR);
            return false;
        }
        struct timespec delay={.tv_nsec=100000000L};(void)nanosleep(&delay,NULL);
    }
}
/* No production or fixture authority exists in this source-only lane.
 * This is a hard source gate, not an environment or build switch. Even a
 * mistaken direct call can only parse the bounded request and return 501.
 * A later reviewed caller must supply all raw ingress and execution
 * ownership proofs; do not replace this with client-controlled facts. */
/* B102 native YouDub orchestration. These private typed operations require
 * a separately qualified process/producer owner. Nothing supplies one in
 * this tree. No request controls commands, paths, PID or operator identity. */
typedef enum {YD_VOX, YD_MOSS} yd_provider;
typedef enum {YD_ABSENT,YD_WARMING,YD_READY,YD_IDLE_RELEASED,YD_UNCERTAIN} yd_state;
typedef struct {
    yd_state state; yd_provider provider;
    pid_t pid; uint64_t start_ticks; int pidfd;
} yd_resident;
typedef struct {
    const char *runtime,*python,*bridge,*vox,*moss,*codec;
} yd_paths;
typedef struct {
    /* Cooperating Rust/C/Python admission fence. Must remain held until
     * leave; neither an advisory lock alone nor a status snapshot suffices. */
    bool (*enter)(int dir,const yd_paths *,const atomic_bool *);
    void (*leave)(void);
    /* Observe pinned pidfd + starttime/UID/exe/exact argv/runtime env and
     * owned Unix peer; ABSENT includes proof no unowned live socket.
     * WARMING never infers readiness from the PID or absent socket.
     * Each observation bounded 400ms; never return a borrowed pidfd. */
    bool (*observe)(int dir,const yd_paths *,yd_resident *,const atomic_bool *);
    /* Stop only the retained exact pidfd/start identity. TERM 5s then
     * KILL 5s, revalidate identity; prove dead socket and own stale files. */
    bool (*stop)(int dir,const yd_paths *,const yd_resident *);
    /* Fixed .videoroll-native-gpu.lock ownership; no probe/spawn until
     * producer fence and GPU gate are both qualified. Probe fixed
     * nvidia-smi memory.free, first line, 8s attempts/2s gap, max3. */
    bool (*gpu_enter)(int dir,const yd_paths *,const atomic_bool *);
    void (*gpu_leave)(void);
    bool (*gpu_free_mib)(int64_t *,const atomic_bool *);
    /* Only trusted reviewed Python + bridge --serve, fixed provider/env,
     * owned receipt, detached session, exact launch PID file and log
     * offset before returning. Return true only for confirmed new child.
     * Uncertain launch is retained, never a fabricated successful receipt. */
    bool (*launch)(int dir,const yd_paths *,yd_provider,yd_resident *,const atomic_bool *);
} yd_operator;
static const yd_operator *qualified_youdub_operator(void);
static bool yd_identity(const yd_resident *r){
    return r->pid>=2&&r->start_ticks>0U&&r->pidfd>=0;
}
static void yd_clear(yd_resident *r){
    if(r->pidfd>=0)close(r->pidfd);
    *r=(yd_resident){.state=YD_UNCERTAIN,.pidfd=-1};
}
static bool yd_path(char out[PATH_MAX],const char *root,const char *suffix){
    int n=snprintf(out,PATH_MAX,"%s/%s",root,suffix);
    return n>0&&n<PATH_MAX;
}
static bool yd_entry(const char *root,const char *suffix,bool large){
    char path[PATH_MAX];struct stat st;
    return yd_path(path,root,suffix)&&trusted_entry(path,false,false)&&
      lstat(path,&st)==0&&secure_meta(&st,false)&&(!large||st.st_size>1000000000LL);
}
static bool yd_ready(const yd_paths *p,yd_provider provider){
    if(!trusted_entry(p->python,false,true)||
       !yd_entry(p->runtime,"backend/app/pipeline.py",false)||
       !yd_entry(p->runtime,"submodule/demucs/demucs/api.py",false))return false;
    if(provider==YD_VOX)return yd_entry(p->vox,"model.safetensors",true)&&yd_entry(p->vox,"audiovae.pth",false);
    if(!yd_entry(p->moss,"config.json",false)||!yd_entry(p->moss,"chat_template.jinja",false)||
       !yd_entry(p->moss,"model.safetensors.index.json",false)||!yd_entry(p->codec,"config.json",false)||
       !yd_entry(p->codec,"model.safetensors.index.json",false))return false;
    char leaf[64];
    for(unsigned i=1;i<=4U;++i){
        (void)snprintf(leaf,sizeof(leaf),"model-%05u-of-00004.safetensors",i);
        if(!yd_entry(p->moss,leaf,true))return false;
    }
    for(unsigned i=1;i<=2U;++i){
        (void)snprintf(leaf,sizeof(leaf),"model-%05u-of-00002.safetensors",i);
        if(!yd_entry(p->codec,leaf,true))return false;
    }
    return true;
}
#define YD_CONTROL "videoroll-control.json"
#define YD_LOCK ".videoroll-control.lock"
#define YD_START_LOCK ".videoroll-resident-start.lock"
#define YD_CONTROL_CAP 65536U
typedef struct {bool absent;struct stat before;yyjson_doc *value;} yd_control;
static bool yd_same_stamp(const struct stat *a,const struct stat *b){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
      a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&a->st_nlink==b->st_nlink&&
      a->st_size==b->st_size&&a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
      a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static bool yd_control_same(int dir,const yd_control *v){
    struct stat now;
    int rc=fstatat(dir,YD_CONTROL,&now,AT_SYMLINK_NOFOLLOW);
    if(v->absent)return rc!=0&&errno==ENOENT;
    return rc==0&&secure_meta(&now,false)&&now.st_nlink==1&&yd_same_stamp(&now,&v->before);
}
static bool yd_load(int dir,yd_control *v){
    memset(v,0,sizeof(*v));char *raw=NULL,*canon=NULL;size_t n=0,cn=0;vr_json_document *doc=NULL;
    vr_error e;int pin=openat(dir,YD_CONTROL,O_PATH|O_NOFOLLOW|O_CLOEXEC),fd=-1;
    bool ok=false;
    if(pin<0){if(errno!=ENOENT)return false;v->absent=true;v->value=yyjson_read("{}",2U,0);return v->value!=NULL;}
    if(fstat(pin,&v->before)!=0||!secure_meta(&v->before,false)||v->before.st_nlink!=1||
       v->before.st_size<0||v->before.st_size>YD_CONTROL_CAP||!yd_control_same(dir,v))goto done;
    /* Reopen the pinned regular inode, never an unqualified path or device. */
    char proc[64];struct stat opened;
    (void)snprintf(proc,sizeof(proc),"/proc/self/fd/%d",pin);
    fd=open(proc,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(fd<0||fstat(fd,&opened)!=0||!yd_same_stamp(&opened,&v->before))goto done;
    n=(size_t)v->before.st_size;raw=malloc(n+1U);if(!raw)goto done;
    size_t used=0;while(used<n){ssize_t got=read(fd,raw+used,n-used);if(got<0&&errno==EINTR)continue;if(got<=0)goto done;used+=(size_t)got;}
    char extra;ssize_t k;do k=read(fd,&extra,1U);while(k<0&&errno==EINTR);
    if(k!=0||!yd_control_same(dir,v))goto done;
    /* A malformed bounded file is retained, rather than overwriting unknown
     * state. Original nonobject JSON is replaced with an object on write. */
    if(!depth_ok(raw,n)||!vr_json_parse(raw,n,YD_CONTROL_CAP,&doc,&e)||
       !vr_json_write_canonical(doc,YD_CONTROL_CAP,&canon,&cn,&e))goto done;
    v->value=yyjson_read(canon,cn,0);ok=v->value!=NULL;
done:
    if(fd>=0)close(fd);close(pin);free(raw);free(canon);vr_json_document_free(doc);return ok;
}
static bool yd_named_lock(int dir,int fd,const char *fixed_name){
    struct stat a,b;
    return fd>=0&&fstat(fd,&a)==0&&fstatat(dir,fixed_name,&b,AT_SYMLINK_NOFOLLOW)==0&&
      secure_meta(&a,false)&&secure_meta(&b,false)&&a.st_nlink==1&&b.st_nlink==1&&
      a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
}
static int yd_lock(int dir,const char *fixed_name,const atomic_bool *cancel){
    int pin=openat(dir,fixed_name,O_PATH|O_NOFOLLOW|O_CLOEXEC),fd=-1;
    if(pin<0){
        if(errno!=ENOENT)return -1;
        fd=openat(dir,fixed_name,O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC,0600);
    }else{
        struct stat a,b;char proc[64];
        if(!yd_named_lock(dir,pin,fixed_name)||fstat(pin,&a)!=0){close(pin);return -1;}
        (void)snprintf(proc,sizeof(proc),"/proc/self/fd/%d",pin);
        fd=open(proc,O_RDWR|O_NONBLOCK|O_CLOEXEC);
        bool exact=fd>=0&&fstat(fd,&b)==0&&a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
        close(pin);if(!exact){if(fd>=0)close(fd);return -1;}
    }
    if(!yd_named_lock(dir,fd,fixed_name)){if(fd>=0)close(fd);return -1;}
    int64_t now=ms_now();if(now<0){close(fd);return -1;}const int64_t end=now+10000LL;
    while(!cancelled(cancel)){
        if(flock(fd,LOCK_EX|LOCK_NB)==0){if(yd_named_lock(dir,fd,fixed_name))return fd;break;}
        if(errno!=EWOULDBLOCK&&errno!=EAGAIN)break;
        now=ms_now();if(now<0||now>=end)break;
        struct timespec delay={.tv_nsec=100000000L};(void)nanosleep(&delay,NULL);
    }
    close(fd);return -1;
}
static unsigned yd_busy(vr_db_pool *db,bool transition,const atomic_bool *cancel){
    if(!transition)return 200U;
    static const char py[]="SELECT count(*) FROM dubbing_jobs WHERE request_json->>'model_path' IN ('youdub:voxcpm2','youdub:moss-tts') AND status IN('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')";
    static const char rs[]="SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND (j.state='awaiting' OR (j.state IN ('running','processing') AND j.lease_until>now()) OR (w.state IN ('running','paused') AND w.generation=j.generation AND j.state IN ('pending','running','processing')))";
    vr_db_transaction *tx=NULL;vr_error e;bool python=false,rust=false;
    bool ok=!cancelled(cancel)&&vr_db_transaction_begin(db,&tx,&e)&&
      tx_command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&e)&&
      tx_command(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&e)&&
      tx_count(tx,py,0,NULL,&python,&e)&&tx_count(tx,rs,0,NULL,&rust,&e)&&!cancelled(cancel);
    if(tx)vr_db_transaction_rollback(tx);
    return !ok?500U:(python||rust?409U:200U);
}
typedef enum {YD_UNWRITTEN,YD_PERSISTED,YD_COMMIT_UNCERTAIN} yd_persist;
/* Private retained one-use settings attempt; never serialized in response.
 * Legacy writer gets no attempt and keeps its exact behavior. Future
 * process-crash recovery still needs durable owner receipt qualification. */
typedef struct {
    char temp_name[64];dev_t temp_dev;ino_t temp_ino;
    bool temp_planned,temp_create_attempted,temp_created,temp_identity_known,write_complete,file_sync_confirmed;
    bool temp_close_attempted,temp_close_uncertain,rename_attempted,rename_confirmed,dir_sync_confirmed,commit_confirmed;
    bool readback_pin_opened,readback_fd_opened,readback_close_uncertain,verified;
    bool producer_enter_attempted,producer_entered,producer_leave_attempted,producer_release_uncertain,lock_close_uncertain,runtime_close_uncertain;
    bool cancel_after_commit,status_attempted,status_failed;
} yd_settings_attempt;
/* Qualified settings writer reuses original native atomic persistence.
 * The legacy toggle path passes NULL runtime and retains its prior
 * behavior. New private caller proves its runtime/control lock and
 * retains any uncertain temporary pathname instead of unlinking it. */
static bool yd_persist_scope(int dir,const char *runtime,int lock,const atomic_bool *cancel){
    return !runtime||(!cancelled(cancel)&&same_runtime(runtime,dir)&&yd_named_lock(dir,lock,YD_LOCK));
}
static bool yd_verified_control_bytes(int dir,const struct stat *expected,const char *raw,size_t n,const atomic_bool *cancel,yd_settings_attempt *attempt){
    int pin=openat(dir,YD_CONTROL,O_PATH|O_NOFOLLOW|O_CLOEXEC),fd=-1;struct stat a,b;bool ok=false;
    if(pin<0)return false;
    attempt->readback_pin_opened=true;
    if(fstat(pin,&a)||!secure_meta(&a,false)||!yd_same_stamp(&a,expected)||a.st_nlink!=1||a.st_size!=(off_t)(n+1U))goto done;
    char path[64];(void)snprintf(path,sizeof(path),"/proc/self/fd/%d",pin);
    fd=open(path,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)goto done;attempt->readback_fd_opened=true;
    if(fstat(fd,&b)||!yd_same_stamp(&a,&b))goto done;
    char bytes[4096];size_t at=0;
    while(at<n+1U&&!cancelled(cancel)){
        size_t max=n+1U-at;if(max>sizeof(bytes))max=sizeof(bytes);
        ssize_t got=read(fd,bytes,max);if(got<0&&errno==EINTR)continue;if(got<=0)goto done;
        size_t count=(size_t)got,plain=at<n?n-at:0;if(plain>count)plain=count;
        if((plain&&memcmp(bytes,raw+at,plain))||(count>plain&&(count-plain!=1U||bytes[plain]!='\n')))goto done;
        at+=count;
    }
    if(at!=n+1U||cancelled(cancel))goto done;
    char extra;ssize_t k;do{k=read(fd,&extra,1U);}while(k<0&&errno==EINTR&&!cancelled(cancel));
    if(k==0&&!cancelled(cancel)&&!fstat(fd,&b)&&yd_same_stamp(&a,&b)&&
       !fstatat(dir,YD_CONTROL,&b,AT_SYMLINK_NOFOLLOW)&&yd_same_stamp(&a,&b))ok=true;
done:
    if(fd>=0&&close(fd)!=0){attempt->readback_close_uncertain=true;ok=false;}
    if(close(pin)!=0){attempt->readback_close_uncertain=true;ok=false;}return ok;
}
static yd_persist yd_persist_doc(int dir,const yd_control *old,yyjson_mut_doc *doc,
    const char *runtime,int lock,const atomic_bool *cancel,yd_settings_attempt *attempt){
    char *raw=NULL;size_t n=0;yd_persist result=YD_UNWRITTEN;
    if((runtime&&!attempt)||(!runtime&&attempt)||!yd_persist_scope(dir,runtime,lock,cancel))goto done;
    raw=yyjson_mut_write(doc,0,&n);
    if(!raw||!n||n>YD_CONTROL_CAP-1U||!yd_control_same(dir,old))goto done;
    unsigned char random[16];char name[64];static const char hex[]="0123456789abcdef";
    if(!random_bytes(random,sizeof(random)))goto done;
    memcpy(name,".control-",9U);
    for(size_t i=0;i<16U;++i){name[9U+i*2U]=hex[random[i]>>4];name[10U+i*2U]=hex[random[i]&15U];}
    name[41]=0;
    if(runtime&&!yd_persist_scope(dir,runtime,lock,cancel))goto done;
    if(attempt){
        memcpy(attempt->temp_name,name,42U);attempt->temp_planned=true;
        attempt->temp_create_attempted=true;
        result=YD_COMMIT_UNCERTAIN; /* after pathname creation attempt, retain exact named evidence even on unknown */
    }
    int fd=openat(dir,name,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);if(fd<0)goto done;
    if(attempt)attempt->temp_created=true;
    struct stat own,now;bool known=fstat(fd,&own)==0;
    if(attempt&&known){attempt->temp_identity_known=true;attempt->temp_dev=own.st_dev;attempt->temp_ino=own.st_ino;}
    bool identified=known&&secure_meta(&own,false)&&own.st_nlink==1,ok=identified;
    size_t off=0;
    while(ok&&off<n+1U&&(!runtime||!cancelled(cancel))){const char *src=off<n?raw+off:"\n";size_t remain=off<n?n-off:1U;ssize_t k=write(fd,src,remain);if(k<0&&errno==EINTR)continue;if(k<=0)ok=false;else off+=(size_t)k;}
    if(runtime&&off!=n+1U)ok=false;
    if(attempt&&ok)attempt->write_complete=true;
    if(ok)ok=fsync(fd)==0;
    if(attempt&&ok)attempt->file_sync_confirmed=true;
    struct stat written={0};
    if(runtime&&ok)ok=fstat(fd,&written)==0&&secure_meta(&written,false)&&written.st_nlink==1&&
        written.st_dev==own.st_dev&&written.st_ino==own.st_ino&&written.st_size==(off_t)(n+1U);
    if(attempt)attempt->temp_close_attempted=true;
    if(close(fd)!=0){if(attempt)attempt->temp_close_uncertain=true;ok=false;}
    bool named=identified&&fstatat(dir,name,&now,AT_SYMLINK_NOFOLLOW)==0&&now.st_dev==own.st_dev&&now.st_ino==own.st_ino;
    if(ok&&named&&(!runtime||yd_same_stamp(&now,&written))&&yd_control_same(dir,old)&&yd_persist_scope(dir,runtime,lock,cancel)){
        result=YD_COMMIT_UNCERTAIN;
        if(attempt)attempt->rename_attempted=true;
        if(renameat(dir,name,dir,YD_CONTROL)==0){
            if(attempt)attempt->rename_confirmed=true;
            if(fsync(dir)==0){
                if(attempt){attempt->dir_sync_confirmed=true;attempt->commit_confirmed=true;}
                if(!runtime||(fstatat(dir,YD_CONTROL,&now,AT_SYMLINK_NOFOLLOW)==0&&secure_meta(&now,false)&&
                   now.st_nlink==1&&now.st_dev==written.st_dev&&now.st_ino==written.st_ino&&now.st_size==written.st_size&&
                   now.st_mtim.tv_sec==written.st_mtim.tv_sec&&now.st_mtim.tv_nsec==written.st_mtim.tv_nsec&&
                   yd_verified_control_bytes(dir,&now,raw,n,cancel,attempt)&&
                   yd_persist_scope(dir,runtime,lock,cancel))){
                    result=YD_PERSISTED;if(attempt)attempt->verified=true;
                }
            }
        }
        goto done; /* Retain uncertainty after any rename attempt. */
    }
    if(!runtime&&named&&fstatat(dir,name,&now,AT_SYMLINK_NOFOLLOW)==0&&now.st_dev==own.st_dev&&now.st_ino==own.st_ino)(void)unlinkat(dir,name,0);
done:
    free(raw);return result;
}
static yd_persist yd_write(int dir,const yd_control *old,bool enabled,bool resident){
    yyjson_mut_doc *doc=yyjson_mut_doc_new(NULL);if(!doc)return YD_UNWRITTEN;
    yyjson_val *original=yyjson_doc_get_root(old->value);
    yyjson_mut_val *root=yyjson_is_obj(original)?yyjson_val_mut_copy(doc,original):yyjson_mut_obj(doc);
    yd_persist result=YD_UNWRITTEN;
    if(root&&yyjson_mut_obj_put(root,yyjson_mut_str(doc,"enabled"),yyjson_mut_bool(doc,enabled))&&
       yyjson_mut_obj_put(root,yyjson_mut_str(doc,"resident"),yyjson_mut_bool(doc,resident))){
        yyjson_mut_doc_set_root(doc,root);result=yd_persist_doc(dir,old,doc,NULL,-1,NULL,NULL);
    }
    yyjson_mut_doc_free(doc);return result;
}
#if defined(VR_WITH_YD_RESIDENT_OBSERVE_SOURCE) && VR_WITH_YD_RESIDENT_OBSERVE_SOURCE == 1
#include "dubbing_resident_observe.inc"
#if defined(VR_WITH_YD_RESIDENT_STOP_SOURCE) && VR_WITH_YD_RESIDENT_STOP_SOURCE == 1
#include "dubbing_resident_stop.inc"
#endif
#endif
static const yd_operator *qualified_youdub_operator(void){
#if defined(VR_WITH_YD_RESIDENT_OBSERVE_SOURCE) && VR_WITH_YD_RESIDENT_OBSERVE_SOURCE == 1
    /* Concrete observe source exists, but no producer authority, complete
     * operator or callback binding exists. Never install a partial operator. */
    (void)yd_observe_owned;
#if defined(VR_WITH_YD_RESIDENT_STOP_SOURCE) && VR_WITH_YD_RESIDENT_STOP_SOURCE == 1
    (void)yd_stop_owned;
#endif
#endif
    return NULL;
}
static unsigned int yd_control_run(const vr_config *config,vr_db_pool *db,
        const engine_request *req,const atomic_bool *cancel,char **body){
    if(req->model_set)return reply(body,400U,"invalid input: model selection requires Index-Echo");
    const yd_operator *op=qualified_youdub_operator();
    /* No operator is available. Even if the outer B95 gate were changed,
     * fail before querying paths, DB, files, GPU or process state. */
    if(!op||!op->enter||!op->leave||!op->observe||!op->stop||!op->gpu_enter||!op->gpu_leave||!op->gpu_free_mib||!op->launch)
        return reply(body,501U,"C native YouDub resident operator is not qualified");
    yd_paths p={0};char py[PATH_MAX],vox[PATH_MAX];
    p.runtime=config->youdub_runtime?config->youdub_runtime:getenv("VIDEOROLL_YOUDUB_RUNTIME");
    if(!p.runtime)p.runtime="/DATA/youdub-runtime";
    p.python=config->youdub_python?config->youdub_python:getenv("VIDEOROLL_YOUDUB_PYTHON");
    if(!p.python){if(!yd_path(py,p.runtime,"venv/bin/python"))return reply(body,409U,"conflict: YouDub runtime not qualified");p.python=py;}
    p.bridge=config->youdub_bridge?config->youdub_bridge:getenv("VIDEOROLL_V2_YOUDUB_BRIDGE");
    p.vox=getenv("VOXCPM_MODEL_DIR");
    if(!p.vox){if(!yd_path(vox,p.runtime,"models/OpenBMB__VoxCPM2-modelscope"))return reply(body,409U,"conflict: YouDub model path not qualified");p.vox=vox;}
    p.moss=getenv("MOSS_TTS_MODEL_DIR");if(!p.moss)p.moss="/DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5";
    p.codec=getenv("MOSS_TTS_CODEC_DIR");if(!p.codec)p.codec="/DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer";
    if(cancelled(cancel)||!p.bridge||!trusted_entry(p.bridge,false,false))return reply(body,409U,"conflict: YouDub bridge not qualified");
    int dir=trusted_dir(p.runtime,true),lock=-1,start=-1;unsigned status=500U;const char *detail="internal server error";
    bool entered=false,gpu=false,newly=false;yd_control old={0};
    yd_resident seen={.state=YD_UNCERTAIN,.pidfd=-1},launched={.state=YD_UNCERTAIN,.pidfd=-1};
    yd_persist persisted=YD_UNWRITTEN;
    if(dir<0||(lock=yd_lock(dir,YD_LOCK,cancel))<0){status=409U;detail="conflict: YouDub control lock busy or unqualified";goto done;}
    if(!yd_load(dir,&old))goto done;
    yyjson_val *root=yyjson_doc_get_root(old.value),*v=yyjson_obj_get(root,"tts_provider");
    yd_provider provider=YD_VOX;
    if(yyjson_is_str(v)){
        const char *s=yyjson_get_str(v);size_t n=yyjson_get_len(v);
        if(n==8U&&!memcmp(s,"moss-tts",8U))provider=YD_MOSS;
        else if(n!=7U||memcmp(s,"voxcpm2",7U)){status=409U;detail="conflict: YouDub provider not qualified";goto done;}
    }
    const bool was=yyjson_is_true(yyjson_obj_get(root,"resident"));
    const bool requested=(req->resident_set?req->resident:was)&&req->enabled;
    if(req->enabled&&!yd_ready(&p,provider)){status=409U;detail=provider==YD_MOSS?"conflict: YouDub moss-tts runtime/model is not ready":"conflict: YouDub voxcpm2 runtime/model is not ready";goto done;}
    /* Native restart is intentionally not a force-restart flag (Rust ignores
     * it here); only the residency transition/disable active predicate. */
    if(cancelled(cancel)||!op->enter(dir,&p,cancel))goto done;entered=true;
    status=yd_busy(db,!req->enabled||requested!=was,cancel);
    if(status!=200U){if(status==409U)detail="conflict: queued/running YouDub jobs must finish before disabling or changing model residency";goto done;}
    status=502U;detail="upstream temporarily unavailable";
    if((start=yd_lock(dir,YD_START_LOCK,cancel))<0)goto done;
    int64_t now=ms_now();if(now<0)goto done;const int64_t end=now+(provider==YD_MOSS?1800000LL:180000LL);
    for(;;){
        if(cancelled(cancel)||!same_runtime(p.runtime,dir)||!yd_named_lock(dir,lock,YD_LOCK)||!yd_named_lock(dir,start,YD_START_LOCK)||!yd_control_same(dir,&old))goto done;
        yd_clear(&seen);
        if(!op->observe(dir,&p,&seen,cancel)||seen.state==YD_UNCERTAIN)goto done;
        if(seen.state==YD_ABSENT){if(seen.pidfd>=0)goto done;break;}
        if(!yd_identity(&seen))goto done;
        if(!requested||((seen.state==YD_READY||seen.state==YD_IDLE_RELEASED)&&seen.provider!=provider)){
            if(!op->stop(dir,&p,&seen))goto done;
            yd_clear(&seen);
            if(!op->observe(dir,&p,&seen,cancel)||seen.state!=YD_ABSENT||seen.pidfd>=0)goto done;
            break;
        }
        if((seen.state==YD_READY||seen.state==YD_IDLE_RELEASED)&&seen.provider==provider)break;
        if(seen.state!=YD_WARMING||!requested)goto done;
        now=ms_now();if(now<0||now>=end)goto done;
        struct timespec delay={.tv_nsec=500000000L};(void)nanosleep(&delay,NULL);
    }
    if(requested&&seen.state==YD_ABSENT){
        if(cancelled(cancel)||!yd_ready(&p,provider)||!op->gpu_enter(dir,&p,cancel))goto done;
        gpu=true;int64_t mib=0;
        if(!op->gpu_free_mib(&mib,cancel)||mib<(provider==YD_MOSS?24000LL:12000LL)){
            status=409U;detail="conflict: YouDub residency GPU memory gate not satisfied";goto done;
        }
        if(cancelled(cancel)||!same_runtime(p.runtime,dir)||!yd_named_lock(dir,lock,YD_LOCK)||!yd_named_lock(dir,start,YD_START_LOCK)||!yd_control_same(dir,&old))goto done;
        if(!op->launch(dir,&p,provider,&launched,cancel)||!yd_identity(&launched)||launched.provider!=provider)goto done;
        newly=true;
    }
    if(cancelled(cancel)||!same_runtime(p.runtime,dir)||!yd_named_lock(dir,lock,YD_LOCK)||!yd_named_lock(dir,start,YD_START_LOCK)||!yd_control_same(dir,&old))goto done;
    persisted=yd_write(dir,&old,req->enabled,requested);
    if(persisted!=YD_PERSISTED)goto done;
    status=200U;
done:
    /* On a pre-rename error after actual new launch only, compensate by
     * stopping the exact owned receipt. Never stop an existing reused
     * resident or guess after uncertain rename/fsync/identity. */
    if(newly&&persisted==YD_UNWRITTEN&&same_runtime(p.runtime,dir)&&
       yd_named_lock(dir,lock,YD_LOCK)&&yd_named_lock(dir,start,YD_START_LOCK)&&yd_control_same(dir,&old))
        (void)op->stop(dir,&p,&launched);
    yd_clear(&seen);yd_clear(&launched);if(gpu)op->gpu_leave();
    if(entered)op->leave();yyjson_doc_free(old.value);
    if(start>=0)close(start);if(lock>=0)close(lock);if(dir>=0)close(dir);
    return status==200U?vr_dubbing_status(config,db,false,cancel,body):reply(body,status,detail);
}

#include "dubbing_settings_control.inc"
static bool engine_control_authority(void){return false;}

unsigned int vr_dubbing_engine_control_draft(const vr_config *config,vr_db_pool *db,
        const char *data,size_t n,const atomic_bool *cancel,char **body,bool *plain_error){
    *body=NULL;*plain_error=false;engine_request req;
    unsigned int status=parse_engine(data,n,&req);
    if(status!=200U)return engine_parse_response(status,body,plain_error);
    if(!engine_control_authority())
        return reply(body,501U,"C native dubbing engine control is not enabled");
    const char *backend=getenv("VIDEOROLL_V2_DUBBING_BACKEND");
    if(!backend||strcmp(backend,"index-echo")){
        return yd_control_run(config,db,&req,cancel,body);
    }
    if(req.resident_set||((req.restart||req.model_set)&&!req.enabled))
        return reply(body,400U,"invalid input: invalid Index-Echo service control");
    const char *runtime=getenv("VIDEOROLL_V2_INDEX_ECHO_RUNTIME");
    if(req.enabled&&!echo_installed(runtime))
        return reply(body,409U,"conflict: Index-Echo runtime not installed");
    if(!runtime)return reply(body,502U,"upstream temporarily unavailable");
    if(runtime[0]!='/'||!strcmp(runtime,"/"))
        return reply(body,400U,"invalid input: invalid Index-Echo runtime");
    if(cancelled(cancel))return reply(body,502U,"upstream temporarily unavailable");
    int dir=trusted_dir(runtime,true),lock=-1;
    const char *detail="internal server error";status=500U;
    if(dir<0)goto done;
    lock=openat(dir,".videoroll-index-echo-control.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    struct stat st;
    if(lock<0||fstat(lock,&st)||!secure_meta(&st,false)||st.st_nlink!=1)goto done;
    if(flock(lock,LOCK_EX|LOCK_NB)!=0){status=409U;detail="conflict: Index-Echo service control is busy";goto done;}
    bool switching=false;
    if(req.model_set){
        const char *revision=model_revision(req.model);
        if(!revision){status=400U;detail="invalid input: invalid Index-Echo model";goto done;}
        if(!export_installed(req.model)){status=409U;detail="conflict: selected Index-Echo export not installed";goto done;}
        char current[REV_CAP+1];if(!selected_revision(dir,current))goto done;
        switching=strcmp(current,revision)!=0;
    }
    if(cancelled(cancel)||!same_runtime(runtime,dir)||!same_lock(dir,lock))goto done;
    status=pause_gate(db,&req,switching,cancel);
    if(status==409U){detail="conflict: 配音任务正在执行或存在待恢复任务，禁止停止、重启或切换模型";goto done;}
    if(status!=200U)goto done;
    /* From here on every failure leaves the paused gate durable. Do not
     * infer success from an old listener or attempt a blind start/rollback. */
    status=502U;detail="upstream temporarily unavailable";
    if(req.restart||switching||!req.enabled){
        if(cancelled(cancel)||!same_runtime(runtime,dir)||!same_lock(dir,lock)||!service_verb(false,cancel))goto done;
    }
    if(req.enabled){
        if(cancelled(cancel)||!same_runtime(runtime,dir)||!same_lock(dir,lock))goto done;
        if(switching&&(!export_installed(req.model)||!atomic_selection(dir,req.model)))goto done;
        if(cancelled(cancel)||!same_runtime(runtime,dir)||!same_lock(dir,lock)||!service_verb(true,cancel))goto done;
        if(cancelled(cancel)||!same_runtime(runtime,dir)||!same_lock(dir,lock)||!starting_gate(db,cancel))goto done;
    }
    close(lock);lock=-1;close(dir);dir=-1;
    return vr_dubbing_status(config,db,false,cancel,body);
done:
    if(lock>=0)close(lock);
    if(dir>=0)close(dir);
    return reply(body,status,detail);
}
