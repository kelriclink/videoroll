#define _GNU_SOURCE
#include "videoroll/dubbing_engine_control_draft.h"
#include "videoroll/dubbing_batch_settings.h"
#include "videoroll/config.h"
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
/* Operator-configured installation paths can pass through a deployment or
 * venv symlink. Runtime state and lock paths still use descriptor traversal. */
static bool trusted_installation(const char *path, bool directory, bool executable) {
    char resolved[PATH_MAX];
    return path && path[0] == '/' && realpath(path, resolved) &&
        trusted_entry(resolved, directory, executable);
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
    if(!trusted_installation(getenv("VIDEOROLL_V2_INDEX_ECHO_PYTHON"),false,true)||
       !trusted_installation(getenv("VIDEOROLL_V2_INDEX_ECHO_SCRIPT"),false,false)||
       !trusted_installation(getenv("VIDEOROLL_V2_INDEX_ECHO_UPSTREAM"),true,false))return false;
    int fd=trusted_dir(runtime,false);
    if(fd<0&&errno!=ENOENT)return false;
    char rev[REV_CAP+1];bool ok=selected_revision(fd,rev);
    if(fd>=0)close(fd);
    return ok;
}
static bool export_installed(int model){
    const char *path=model==MODEL_2B?vr_config_index_echo_2b_model_dir():
        model==MODEL_9B?vr_config_index_echo_9b_model_dir():NULL;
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
/* Only the operator-configured Index-Echo service is operated through systemd.
 * The child remains owned and unreaped until waitpid finishes. */
static bool service_verb(bool start,const atomic_bool *cancel){
    const char *systemctl=vr_config_systemctl_path();
    const char *unit=vr_config_index_echo_service_unit();
    struct stat executable;
    if(cancelled(cancel)||!trusted_entry(systemctl,false,true)||
       lstat(systemctl,&executable)!=0||executable.st_uid!=0||
       !S_ISREG(executable.st_mode)||(executable.st_mode&0022U))return false;
    struct sigaction action;
    if(sigaction(SIGCHLD,NULL,&action)||action.sa_handler!=SIG_DFL||(action.sa_flags&SA_NOCLDWAIT))return false;
    int64_t now=ms_now();if(now<0)return false;int64_t deadline=now+100000LL;
    int null=open("/dev/null",O_RDWR|O_CLOEXEC);if(null<0)return false;
    if(null<3){int newfd=fcntl(null,F_DUPFD_CLOEXEC,3);close(null);if(newfd<0)return false;null=newfd;}
    char *const start_argv[]={(char*)systemctl,(char*)"--no-ask-password",(char*)"--no-block",(char*)"start",(char*)unit,NULL};
    char *const stop_argv[]={(char*)systemctl,(char*)"--no-ask-password",(char*)"stop",(char*)unit,NULL};
    char *const envp[]={NULL};pid_t parent=getpid();
    pid_t pid=_Fork();
    if(pid==0){
        if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent||
           dup2(null,0)<0||dup2(null,1)<0||dup2(null,2)<0||close_range(3U,UINT_MAX,0)!=0)_exit(126);
        execve(systemctl,start?start_argv:stop_argv,envp);_exit(127);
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
typedef enum {YD_VOX, YD_MOSS} yd_provider;
typedef struct {
    const char *runtime,*python,*bridge,*vox,*moss,*codec;
} yd_paths;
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
    if(!trusted_installation(p->python,false,true)||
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
static int yd_lock_for(int dir,const char *fixed_name,int64_t wait_ms,const atomic_bool *cancel){
    int pin=openat(dir,fixed_name,O_PATH|O_NOFOLLOW|O_CLOEXEC),fd=-1;
    if(pin<0){
        if(errno!=ENOENT)return -1;
        fd=openat(dir,fixed_name,O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC,0600);
        if(fd<0&&errno==EEXIST)pin=openat(dir,fixed_name,O_PATH|O_NOFOLLOW|O_CLOEXEC);
    }
    if(pin>=0){
        struct stat a,b;char proc[64];
        if(!yd_named_lock(dir,pin,fixed_name)||fstat(pin,&a)!=0){close(pin);return -1;}
        (void)snprintf(proc,sizeof(proc),"/proc/self/fd/%d",pin);
        fd=open(proc,O_RDWR|O_NONBLOCK|O_CLOEXEC);
        bool exact=fd>=0&&fstat(fd,&b)==0&&a.st_dev==b.st_dev&&a.st_ino==b.st_ino;
        close(pin);if(!exact){if(fd>=0)close(fd);return -1;}
    }
    if(!yd_named_lock(dir,fd,fixed_name)){if(fd>=0)close(fd);return -1;}
    int64_t now=ms_now();if(now<0){close(fd);return -1;}const int64_t end=now+wait_ms;
    while(!cancelled(cancel)){
        if(flock(fd,LOCK_EX|LOCK_NB)==0){if(yd_named_lock(dir,fd,fixed_name))return fd;break;}
        if(errno!=EWOULDBLOCK&&errno!=EAGAIN)break;
        now=ms_now();if(now<0||now>=end)break;
        struct timespec delay={.tv_nsec=100000000L};(void)nanosleep(&delay,NULL);
    }
    close(fd);return -1;
}
static int yd_lock(int dir,const char *fixed_name,const atomic_bool *cancel){
    return yd_lock_for(dir,fixed_name,10000LL,cancel);
}
static bool yd_resident_files_absent(int dir) {
    static const char *const files[] = {
        "voxcpm-resident.pid", "voxcpm-resident.sock", "voxcpm-resident.launch.json"
    };
    struct stat st;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        if (fstatat(dir, files[i], &st, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT) return false;
    return true;
}
static unsigned yd_busy_guard(vr_db_pool *db,bool transition,const atomic_bool *cancel,vr_db_transaction **guard){
    if(!transition)return 200U;
    static const char py[]="SELECT count(*) FROM dubbing_jobs WHERE request_json->>'model_path' IN ('youdub:voxcpm2','youdub:moss-tts') AND status IN('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')";
    static const char rs[]="SELECT count(*) FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id WHERE j.stage='dubbing' AND (j.state='awaiting' OR (j.state IN ('running','processing') AND j.lease_until>now()) OR (w.state IN ('running','paused') AND w.generation=j.generation AND j.state IN ('pending','running','processing')))";
    vr_db_transaction *tx=NULL;vr_error e;bool python=false,rust=false;
    bool ok=!cancelled(cancel)&&vr_db_transaction_begin(db,&tx,&e)&&
      tx_command(tx,"SET LOCAL statement_timeout='5000ms'",0,NULL,&e)&&
      tx_command(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&e)&&
      tx_count(tx,py,0,NULL,&python,&e)&&tx_count(tx,rs,0,NULL,&rust,&e)&&!cancelled(cancel);
    if(ok&&!python&&!rust&&guard)*guard=tx;
    else if(tx)vr_db_transaction_rollback(tx);
    return !ok?500U:(python||rust?409U:200U);
}
typedef enum {YD_UNWRITTEN,YD_PERSISTED,YD_COMMIT_UNCERTAIN} yd_persist;
static bool yd_persist_scope(int dir, const char *runtime, int lock) {
    return same_runtime(runtime, dir) && yd_named_lock(dir, lock, YD_LOCK);
}

static bool yd_write_bytes(int fd, const char *bytes, size_t length) {
    size_t used = 0;
    while (used < length) {
        ssize_t n = write(fd, bytes + used, length - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        used += (size_t)n;
    }
    return true;
}

static yd_persist yd_persist_doc(int dir, const yd_control *old, yyjson_mut_doc *doc,
        const char *runtime, int lock, const atomic_bool *cancel) {
    if (cancelled(cancel) || !yd_persist_scope(dir, runtime, lock) || !yd_control_same(dir, old))
        return YD_UNWRITTEN;
    size_t length = 0;
    char *raw = yyjson_mut_write(doc, 0, &length);
    unsigned char random[16];
    if (!raw || length == 0 || length > YD_CONTROL_CAP - 1U || !random_bytes(random, sizeof(random))) {
        free(raw);
        return YD_UNWRITTEN;
    }
    static const char hex[] = "0123456789abcdef";
    char temp[42] = ".control-";
    for (size_t i = 0; i < sizeof(random); ++i) {
        temp[9U + 2U*i] = hex[random[i] >> 4U];
        temp[10U + 2U*i] = hex[random[i] & 15U];
    }
    int fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        free(raw);
        return YD_UNWRITTEN;
    }
    struct stat created, written, current;
    bool identified = fstat(fd, &created) == 0 && secure_meta(&created, false) && created.st_nlink == 1;
    bool complete = identified && yd_write_bytes(fd, raw, length) && yd_write_bytes(fd, "\n", 1U) &&
        fsync(fd) == 0 && fstat(fd, &written) == 0 && written.st_size == (off_t)(length + 1U);
    if (close(fd) != 0) complete = false;
    free(raw);

    bool named = identified && fstatat(dir, temp, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
        created.st_dev == current.st_dev && created.st_ino == current.st_ino;
    if (!complete || !named || !yd_same_stamp(&written, &current) || cancelled(cancel) ||
            !yd_control_same(dir, old) || !yd_persist_scope(dir, runtime, lock)) {
        if (named && fstatat(dir, temp, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
                created.st_dev == current.st_dev && created.st_ino == current.st_ino)
            (void)unlinkat(dir, temp, 0);
        return YD_UNWRITTEN;
    }
    /* After attempting replacement, retain ownership evidence until the
     * new document and directory sync have both been confirmed. */
    if (renameat(dir, temp, dir, YD_CONTROL) != 0 || fsync(dir) != 0 ||
            fstatat(dir, YD_CONTROL, &current, AT_SYMLINK_NOFOLLOW) != 0 ||
            !secure_meta(&current, false) || current.st_nlink != 1 ||
            written.st_dev != current.st_dev || written.st_ino != current.st_ino ||
            written.st_size != current.st_size || written.st_mtim.tv_sec != current.st_mtim.tv_sec ||
            written.st_mtim.tv_nsec != current.st_mtim.tv_nsec || !yd_persist_scope(dir, runtime, lock))
        return YD_COMMIT_UNCERTAIN;
    return YD_PERSISTED;
}

static yd_persist yd_write(int dir, const yd_control *old, bool enabled, bool resident,
        const char *runtime, int lock, const atomic_bool *cancel) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return YD_UNWRITTEN;
    yyjson_val *original = yyjson_doc_get_root(old->value);
    yyjson_mut_val *root = yyjson_is_obj(original) ? yyjson_val_mut_copy(doc, original) : yyjson_mut_obj(doc);
    yd_persist result = YD_UNWRITTEN;
    if (root && yyjson_mut_obj_put(root, yyjson_mut_str(doc, "enabled"), yyjson_mut_bool(doc, enabled)) &&
            yyjson_mut_obj_put(root, yyjson_mut_str(doc, "resident"), yyjson_mut_bool(doc, resident))) {
        yyjson_mut_doc_set_root(doc, root);
        result = yd_persist_doc(dir, old, doc, runtime, lock, cancel);
    }
    yyjson_mut_doc_free(doc);
    return result;
}
#include "dubbing_resident_shutdown.inc"
#include "dubbing_resident_launch.inc"

static bool setting_paths(const vr_config *config, const char *runtime, yd_paths *paths,
    char python[PATH_MAX], char vox[PATH_MAX]);

static unsigned yd_control_run(const vr_config *config, vr_db_pool *db,
        const engine_request *req, const atomic_bool *cancel, char **body) {
    if (req->model_set) return reply(body, 400U, "invalid input: model selection requires Index-Echo");
    const char *runtime = config->youdub_runtime ? config->youdub_runtime : getenv("VIDEOROLL_YOUDUB_RUNTIME");
    if (!runtime) runtime = "/DATA/youdub-runtime";
    int dir = trusted_dir(runtime, true), lock = -1, start = -1, pipeline = -1;
    unsigned status = 409U;
    const char *detail = "conflict: YouDub runtime or control lock unavailable";
    char gpu_detail[YD_GPU_DETAIL_CAP];
    yd_control old = {0};
    yd_paths paths = {0};
    char python[PATH_MAX], vox[PATH_MAX];
    vr_db_transaction *admission = NULL;
    yd_new_resident launched = {.pidfd = -1};
    yd_persist saved = YD_UNWRITTEN;
    if (dir < 0 || (lock = yd_lock(dir, YD_LOCK, cancel)) < 0) goto done;
    status = 500U;
    detail = "internal server error";
    if (!yd_load(dir, &old) || !setting_paths(config, runtime, &paths, python, vox)) goto done;
    yyjson_val *root = yyjson_doc_get_root(old.value), *provider_value = yyjson_obj_get(root, "tts_provider");
    bool was_resident = yyjson_is_true(yyjson_obj_get(root, "resident"));
    bool requested = (req->resident_set ? req->resident : was_resident) && req->enabled;
    yd_provider provider = yyjson_equals_str(provider_value, "moss-tts") ? YD_MOSS : YD_VOX;
    if (req->enabled && !yd_ready(&paths, provider)) {
        status = 409U;
        detail = provider == YD_MOSS ? "conflict: YouDub moss-tts runtime/model is not ready" :
            "conflict: YouDub voxcpm2 runtime/model is not ready";
        goto done;
    }
    if ((start = yd_lock(dir, YD_START_LOCK, cancel)) < 0) {
        status = 409U;
        detail = "conflict: resident startup lock busy";
        goto done;
    }
    bool artifacts = !yd_resident_files_absent(dir);
    bool transition = !req->enabled || was_resident != requested;
    if (requested && transition) {
        status = yd_busy_guard(db, true, cancel, NULL);
        if (status != 200U) {
            if (status == 409U) detail = "conflict: queued/running YouDub jobs must finish before disabling or changing model residency";
            goto done;
        }
    }
    bool reuse = false;
    if (requested && artifacts) {
        yd_observation seen = yd_observe_existing(&paths, dir, provider, cancel);
        if (seen == YD_RESIDENT_MATCHING) reuse = true;
        else if (seen == YD_RESIDENT_EXITED || seen == YD_RESIDENT_TIMEOUT || seen == YD_RESIDENT_UNVERIFIED) {
            status = seen == YD_RESIDENT_UNVERIFIED ? 409U : 502U;
            detail = status == 502U ? "upstream temporarily unavailable" :
                "conflict: YouDub resident ownership could not be confirmed";
            goto done;
        }
    }
    bool process_change = !reuse && (requested || artifacts);
    /* The DB fence is never held while polling an already warming process. */
    status = yd_busy_guard(db, transition || process_change, cancel, &admission);
    if (status != 200U) {
        if (status == 409U) detail = "conflict: queued/running YouDub jobs must finish before disabling or changing model residency";
        goto done;
    }
    if (cancelled(cancel) || !same_runtime(runtime, dir) || !yd_named_lock(dir, lock, YD_LOCK) ||
            !yd_named_lock(dir, start, YD_START_LOCK) || !yd_control_same(dir, &old)) {
        status = 409U;
        detail = "conflict: YouDub control changed before update";
        goto done;
    }
    if (process_change) {
        pipeline = yd_lock_for(dir, YD_PIPELINE_LOCK, 0, cancel);
        if (pipeline < 0) {
            status = 409U;
            detail = "conflict: YouDub pipeline is busy";
            goto done;
        }
        if (artifacts && !yd_shutdown_resident(&paths, dir, lock, start, pipeline, true, cancel)) {
            status = 409U;
            detail = "conflict: YouDub resident shutdown could not be confirmed";
            goto done;
        }
        if (requested) {
            if (!yd_gpu_headroom(provider, cancel, gpu_detail)) {
                status = 409U;
                detail = gpu_detail;
                goto done;
            }
            status = yd_launch_resident(&paths, dir, lock, start, pipeline, provider, cancel, &launched, &detail);
            if (status != 200U) goto done;
        }
    }
    /* Once an owned stop has completed, finish the disabling write even if
     * the caller left. A start is committed only while its process is live. */
    if ((requested && cancelled(cancel)) || (!requested && !process_change && cancelled(cancel)) ||
            !same_runtime(runtime, dir) || !yd_named_lock(dir, lock, YD_LOCK) ||
            !yd_named_lock(dir, start, YD_START_LOCK) || !yd_control_same(dir, &old) ||
            (pipeline >= 0 && !yd_named_lock(dir, pipeline, YD_PIPELINE_LOCK)) ||
            (!requested && !yd_resident_files_absent(dir)) ||
            (launched.pidfd >= 0 && shutdown_wait(launched.pidfd, 0) != 0)) {
        status = 409U;
        detail = "conflict: YouDub runtime changed before settings commit";
        goto done;
    }
    saved = yd_write(dir, &old, req->enabled, requested, runtime, lock,
        !requested && process_change ? NULL : cancel);
    if (saved != YD_PERSISTED) {
        status = 500U;
        detail = "internal server error";
    }
done:
    if (launched.pidfd >= 0) {
        if (saved == YD_UNWRITTEN && yd_control_same(dir, &old))
            (void)yd_discard_launch(&paths, dir, lock, start, pipeline, &launched);
        close(launched.pidfd);
    }
    if (admission) vr_db_transaction_rollback(admission);
    if (pipeline >= 0) close(pipeline);
    if (start >= 0) close(start);
    if (lock >= 0) close(lock);
    if (dir >= 0) close(dir);
    yyjson_doc_free(old.value);
    if (cancelled(cancel)) return reply(body, 503U, "service temporarily unavailable");
    return status == 200U ? vr_dubbing_status(config, db, false, cancel, body) : reply(body, status, detail);
}

#include "dubbing_settings_control.inc"
unsigned int vr_dubbing_engine_control(const vr_config *config,vr_db_pool *db,
        const char *data,size_t n,const atomic_bool *cancel,char **body,bool *plain_error){
    if (!config || !db || !body || !plain_error) return 500U;
    *body=NULL;*plain_error=false;engine_request req;
    unsigned int status=parse_engine(data,n,&req);
    if(status!=200U)return engine_parse_response(status,body,plain_error);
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
