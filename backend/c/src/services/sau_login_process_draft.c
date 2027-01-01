#define _GNU_SOURCE
#include "videoroll/sau_login_process_draft.h"
#include "videoroll/crypto.h"
#include "videoroll/config.h"
#include "sau_native_runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>
struct sau_paths {
    char root[PATH_MAX],cookies[PATH_MAX],executable[PATH_MAX];
    char path_env[PATH_MAX+64],home_env[PATH_MAX+8],cookies_env[PATH_MAX+20],python_env[PATH_MAX+16];
};
static bool configured_directory(char *out,size_t cap,const char *path){
    if(!path||path[0]!='/'||strlen(path)>=cap)return false;
    for(const char *s=path;*s;){
        while(*s=='/')s++;
        const char *end=strchr(s,'/');size_t n=end?(size_t)(end-s):strlen(s);
        if((n==1U&&s[0]=='.')||(n==2U&&s[0]=='.'&&s[1]=='.'))return false;
        s+=n;
    }
    strcpy(out,path);size_t n=strlen(out);while(n>1U&&out[n-1U]=='/')out[--n]=0;return true;
}
static bool load_paths(struct sau_paths *p,vr_error *e){
    if(!configured_directory(p->root,sizeof(p->root),vr_config_sau_runtime_dir())||
       !configured_directory(p->cookies,sizeof(p->cookies),vr_config_sau_cookies_dir())||
       !vr_config_sau_executable(p->executable,sizeof(p->executable),e)||p->executable[0]!='/')return false;
    int a=snprintf(p->path_env,sizeof(p->path_env),"PATH=%s/.venv/bin:/usr/bin:/bin",p->root);
    int b=snprintf(p->home_env,sizeof(p->home_env),"HOME=%s",p->root);
    int c=snprintf(p->cookies_env,sizeof(p->cookies_env),"SAU_COOKIES_DIR=%s",p->cookies);
    int d=snprintf(p->python_env,sizeof(p->python_env),"PYTHONPATH=%s",p->root);
    return a>0&&(size_t)a<sizeof(p->path_env)&&b>0&&(size_t)b<sizeof(p->home_env)&&c>0&&(size_t)c<sizeof(p->cookies_env)&&d>0&&(size_t)d<sizeof(p->python_env);
}
/* Configuration selects paths, never authority: pin a real private service
 * directory and compare its no-follow descriptor with both lstat and material. */
static bool directory_path_same(const char *path,const struct stat *expected){
    struct passwd pw,*user=NULL;struct group gr,*group=NULL;char pb[16384],gb[16384];
    struct stat before,opened,after;
    if(getpwnam_r("videoroll",&pw,pb,sizeof(pb),&user)||!user||
       getgrnam_r("videoroll",&gr,gb,sizeof(gb),&group)||!group||
       lstat(path,&before)||!S_ISDIR(before.st_mode)||before.st_uid!=pw.pw_uid||before.st_gid!=gr.gr_gid||
       (before.st_mode&07777U)!=0700U)return false;
    int fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return false;
    bool ok=fstat(fd,&opened)==0&&lstat(path,&after)==0;
    const struct stat *rows[]={&opened,&after,expected};
    for(size_t i=0;ok&&i<3U;i++){const struct stat *s=rows[i];
        ok=s&&S_ISDIR(s->st_mode)&&s->st_dev==before.st_dev&&s->st_ino==before.st_ino&&
           s->st_uid==before.st_uid&&s->st_gid==before.st_gid&&s->st_mode==before.st_mode;}
    close(fd);return ok;
}
#define STATE_MAX (1024U*1024U)
struct vr_sau_login_process {
    vr_sau_login_process_operator op;
    struct sau_paths paths;
    vr_sau_login_runtime rt;
    vr_db_pool *db;
    char id[37],platform[16],name[65],leaf[100],attempt[24],lease[96];
    char *request,*display_env,*headless_env;
    char *secret;size_t secret_size;
    pid_t child;void *reaper;
    bool runtime_ready,uncertain,terminal,committed,exec_released;
    struct stat cookie;
};
static bool authorized(void){
    return vr_sau_runtime_current();
}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool good_name(const char *s){
    if(!s||!s[0]||strlen(s)>64U)return false;
    for(size_t i=0;s[i];i++){
        unsigned char c=(unsigned char)s[i];
        bool a=(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');
        if(!a&&(!i||(c!='_'&&c!='-'&&c!='.')))return false;
    }return true;
}
static bool good_platform(const char *s){return s&&(!strcmp(s,"douyin")||!strcmp(s,"xiaohongshu")||!strcmp(s,"kuaishou"));}
static bool good_uuid(const char *s){
    if(!s||strlen(s)!=36U)return false;
    for(size_t i=0;i<36;i++){char c=s[i];if(i==8||i==13||i==18||i==23){if(c!='-')return false;}
        else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}
    return true;
}
static bool safe_env(const char *s,bool empty){
    if(!s||(!empty&&!*s)||strlen(s)>128)return false;
    for(size_t i=0;s[i];i++){unsigned char c=(unsigned char)s[i];if(c<32||c>=127)return false;}return true;
}
static bool copy(char *dst,size_t cap,const char *s){
    if(!s||!*s||strlen(s)>=cap)return false;memcpy(dst,s,strlen(s)+1);return true;
}
static bool ns_private(void){
#ifdef VR_SAU_NATIVE_RUNTIME
    return vr_sau_runtime_current();
#else
    struct stat a,b;
    return stat("/proc/self/ns/mnt",&a)==0&&stat("/proc/1/ns/mnt",&b)==0&&
        (a.st_dev!=b.st_dev||a.st_ino!=b.st_ino)&&
        stat("/proc/self/ns/net",&a)==0&&stat("/proc/1/ns/net",&b)==0&&
        (a.st_dev!=b.st_dev||a.st_ino!=b.st_ino);
#endif
}
static bool same(const struct stat *a,const struct stat *b,bool file){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&
        a->st_mode==b->st_mode&&(!file||a->st_nlink==b->st_nlink)&&
        (file?S_ISREG(a->st_mode)&&a->st_size==b->st_size&&a->st_ctim.tv_sec==b->st_ctim.tv_sec&&
        a->st_ctim.tv_nsec==b->st_ctim.tv_nsec&&a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec:S_ISDIR(a->st_mode));
}
static bool fd_same(int fd,const struct stat *b,bool file){struct stat a;return fd>=3&&fstat(fd,&a)==0&&same(&a,b,file);}
static bool path_same(const char *path,const struct stat *b,bool file){struct stat a;return lstat(path,&a)==0&&same(&a,b,file);}
static bool runtime(vr_sau_login_process *p,vr_error *e){
    vr_sau_login_runtime *r=&p->rt;struct stat a;
    return ns_private()&&p->op.current_runtime(p->op.context,r,e)&&
        fd_same(r->executable_fd,&r->executable,true)&&path_same(p->paths.executable,&r->executable,true)&&
        fd_same(r->cwd_fd,&r->cwd,false)&&directory_path_same(p->paths.root,&r->cwd)&&
        fd_same(r->cookies_fd,&r->cookies,false)&&directory_path_same(p->paths.cookies,&r->cookies)&&
        fd_same(r->lock_fd,&r->lock,true)&&fstatat(r->cookies_fd,".videoroll-native-check.lock",&a,AT_SYMLINK_NOFOLLOW)==0&&same(&a,&r->lock,true)&&
        r->cookies.st_uid==geteuid()&&(r->cookies.st_mode&0077)==0&&r->lock.st_uid==geteuid()&&r->lock.st_nlink==1;
}
static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){
    vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,args,r,e);
}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){
    return vr_db_transaction_begin(db,tx,e)&&query(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e);
}
static bool commit(vr_db_transaction **tx,vr_error *e){vr_db_transaction *t=*tx;*tx=NULL;return vr_db_transaction_commit(t,e);}
static bool one(vr_db_result *r){unsigned long c=0;return vr_db_result_affected_rows(r,&c)&&c==1;}
static const char *val(vr_db_result *r,size_t c){return vr_db_result_value(r,0,c,NULL);}
static bool claim(vr_sau_login_process *p,bool *empty,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;
    char secs[24];snprintf(secs,sizeof(secs),"%u",p->rt.timeout_ms/1000U+60U);
    *empty=false;
    if(!begin(p->db,&tx,&r,e)||!query(tx,
        "UPDATE operation_inbox SET status='processing',result_json='{\"state\":\"running\",\"message\":\"browser opening; complete login in the new window\"}'::jsonb,"
        " attempt_count=attempt_count+1,lease_owner='rust-sau-login',lease_until=now()+($1::bigint*interval '1 second'),heartbeat_at=now(),updated_at=now()"
        " WHERE id=(SELECT id FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status='pending'"
        " ORDER BY created_at,id LIMIT 1 FOR UPDATE SKIP LOCKED)"
        " RETURNING id::text,request_json->>'platform',request_json->>'account_name',attempt_count::text,lease_until::text,"
        " CASE WHEN octet_length(request_json::text)<=65536 THEN request_json::text END",
        1,(const char *const[]){secs},&r,e))goto out;
    if(vr_db_result_rows(r)==0){*empty=true;ok=commit(&tx,e);goto out;}
    if(vr_db_result_rows(r)!=1||!good_uuid(val(r,0))||!good_platform(val(r,1))||!good_name(val(r,2))||
        !copy(p->id,sizeof(p->id),val(r,0))||!copy(p->platform,sizeof(p->platform),val(r,1))||!copy(p->name,sizeof(p->name),val(r,2))||
        !copy(p->attempt,sizeof(p->attempt),val(r,3))||!copy(p->lease,sizeof(p->lease),val(r,4))||!val(r,5))goto out;
    p->request=strdup(val(r,5));if(!p->request)goto out;
    yyjson_doc *doc=yyjson_read(p->request,strlen(p->request),0);yyjson_val *root=doc?yyjson_doc_get_root(doc):NULL;
    yyjson_val *snap=yyjson_obj_get(root,"snapshot"),*platform=yyjson_obj_get(root,"platform"),*name=yyjson_obj_get(root,"account_name");
    bool typed=yyjson_is_obj(root)&&yyjson_is_str(platform)&&yyjson_is_str(name)&&yyjson_get_len(platform)==strlen(p->platform)&&
        yyjson_get_len(name)==strlen(p->name)&&!strcmp(yyjson_get_str(platform),p->platform)&&!strcmp(yyjson_get_str(name),p->name)&&
        (yyjson_is_null(snap)||(yyjson_is_obj(snap)&&yyjson_obj_size(snap)==4&&good_uuid(yyjson_get_str(yyjson_obj_get(snap,"id")))&&
         yyjson_is_bool(yyjson_obj_get(snap,"is_active"))&&yyjson_is_str(yyjson_obj_get(snap,"check_state"))&&
         (yyjson_is_null(yyjson_obj_get(snap,"rotated_at"))||yyjson_is_str(yyjson_obj_get(snap,"rotated_at")))));
    yyjson_doc_free(doc);if(!typed)goto out;
    snprintf(p->leaf,sizeof(p->leaf),"%s_%s.json",p->platform,p->name);
    ok=commit(&tx,e);if(!ok)p->uncertain=true;
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
/* Exact attempt/lease/request match prevents canceled/recovered/foreign rows
 * from authorizing a browser. Return -1 on unavailable state. */
static int running(vr_sau_login_process *p,vr_error *e){
    vr_db_result *r=NULL;int out=-1;
    if(vr_db_query_params(p->db,"SELECT result_json->>'state' FROM operation_inbox WHERE id=$1::uuid"
        " AND runtime_engine='rust-sau-login' AND status='processing' AND lease_owner='rust-sau-login'"
        " AND attempt_count=$2::integer AND lease_until=$3::timestamptz AND lease_until>now() AND request_json=$4::jsonb",
        4,(const char *const[]){p->id,p->attempt,p->lease,p->request},&r,e)){
        const char *s=vr_db_result_rows(r)==1?val(r,0):NULL;
        if(s&&!strcmp(s,"running"))out=1;
        else if(s&&!strcmp(s,"canceling"))out=0;
    }vr_db_result_free(r);return out;
}
static bool absent(vr_sau_login_process *p){struct stat a;return fstatat(p->rt.cookies_fd,p->leaf,&a,AT_SYMLINK_NOFOLLOW)!=0&&errno==ENOENT;}
static int64_t ms(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?(int64_t)t.tv_sec*1000+t.tv_nsec/1000000:-1;}
static bool reaper(vr_sau_login_process *p,vr_error *e){
    struct sigaction a;return p->reaper&&ns_private()&&sigaction(SIGCHLD,NULL,&a)==0&&a.sa_handler==SIG_DFL&&!(a.sa_flags&SA_NOCLDWAIT)&&
        p->op.current_reaper(p->op.context,p->reaper,p->id,e);
}
static bool peek(pid_t child,siginfo_t *i){
    memset(i,0,sizeof(*i));int rc;do{rc=waitid(P_PID,(id_t)child,i,WEXITED|WNOHANG|WNOWAIT);}while(rc<0&&errno==EINTR);return rc==0;
}
static void pause100(void){struct timespec t={0,100000000L};(void)nanosleep(&t,NULL);}
static void child_fail(int fd){const unsigned char c=1;(void)write(fd,&c,1);_exit(127);}
static void execute(vr_sau_login_process *p,int gate,int errors,int nullfd,pid_t parent){
    struct sigaction sa={0};sa.sa_handler=SIG_DFL;sigemptyset(&sa.sa_mask);
    for(int sig=1;sig<NSIG;sig++)if(sig!=SIGKILL&&sig!=SIGSTOP&&sigaction(sig,&sa,NULL)!=0&&errno!=EINVAL)child_fail(errors);
    if(setpgid(0,0)!=0||prctl(PR_SET_PDEATHSIG,SIGKILL)!=0||getppid()!=parent||prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)!=0||
        fchdir(p->rt.cwd_fd)!=0||dup2(nullfd,0)<0||dup2(nullfd,1)<0||dup2(nullfd,2)<0)child_fail(errors);
    umask(0077);unsigned char c=0;ssize_t n;do{n=read(gate,&c,1);}while(n<0&&errno==EINTR);
    if(n!=1||c!=0x5a||getppid()!=parent)child_fail(errors);
#ifdef SYS_close_range
    if(syscall(SYS_close_range,3U,~0U,4U)!=0)child_fail(errors);
#else
    child_fail(errors);
#endif
    if(fcntl(p->rt.executable_fd,F_SETFD,0)!=0)child_fail(errors);
    sigset_t empty;sigemptyset(&empty);if(sigprocmask(SIG_SETMASK,&empty,NULL)!=0)child_fail(errors);
    char *const argv[]={p->paths.executable,p->platform,"login","--account",p->name,"--headed",NULL};
    char *const env[]={p->paths.path_env,p->paths.home_env,p->paths.cookies_env,p->paths.python_env,"LANG=C.UTF-8",p->display_env,p->headless_env,"PYTHONDONTWRITEBYTECODE=1",NULL};
#ifdef SYS_execveat
    syscall(SYS_execveat,p->rt.executable_fd,"",argv,env,AT_EMPTY_PATH);
#endif
    child_fail(errors);
}
static bool safe_release(vr_sau_login_process *p,int fd){
    sigset_t sig,old,pending;sigemptyset(&sig);sigaddset(&sig,SIGPIPE);
    if(pthread_sigmask(SIG_BLOCK,&sig,&old)!=0)return false;
    if(sigpending(&pending)!=0){if(pthread_sigmask(SIG_SETMASK,&old,NULL)!=0)p->uncertain=true;return false;}
    bool was=sigismember(&pending,SIGPIPE)==1;
    unsigned char b=0x5a;ssize_t n;do{n=write(fd,&b,1);}while(n<0&&errno==EINTR);
    if(n<0&&errno==EPIPE&&!was){struct timespec zero={0};(void)sigtimedwait(&sig,NULL,&zero);}
    if(pthread_sigmask(SIG_SETMASK,&old,NULL)!=0)p->uncertain=true;
    return n==1;
}
static bool launch(vr_sau_login_process *p,const atomic_bool *cancel,const char **state,const char **message,vr_error *e){
    int go[2]={-1,-1},err[2]={-1,-1},nullfd=-1;bool ok=false,released=false;
    bool group=false,attached=false,peeked=false;int64_t start=ms();
    *state="failed";*message="SAU login process could not start";
    if(!active(cancel)||!runtime(p,e)){p->uncertain=true;goto out;}
    if(!absent(p)){*message="SAU cookie file already exists; verify stale file before retry";p->terminal=true;return true;}
    int prior=running(p,e);
    if(prior<0){p->uncertain=true;goto out;}
    if(prior==0){*state="canceled";*message="login canceled";p->terminal=true;return true;}
    if(start<0||start>INT64_MAX-(int64_t)p->rt.timeout_ms-10000||pipe2(go,O_CLOEXEC)!=0||pipe2(err,O_CLOEXEC|O_NONBLOCK)!=0||
        (nullfd=open("/dev/null",O_RDWR|O_CLOEXEC|O_NOFOLLOW))<0)goto out;
    struct stat st;if(fstat(nullfd,&st)!=0||!S_ISCHR(st.st_mode)||major(st.st_rdev)!=1||minor(st.st_rdev)!=3)goto out;
    if(!p->op.claim_reaper(p->op.context,p->id,&p->reaper,e)||!reaper(p,e)){p->uncertain=true;goto out;}
    sigset_t all,old;sigfillset(&all);
    if(pthread_sigmask(SIG_SETMASK,&all,&old)!=0){p->uncertain=true;goto out;}
    pid_t parent=getpid(),child=_Fork();
    if(child==0){close(go[1]);close(err[0]);execute(p,go[0],err[1],nullfd,parent);}
    bool restored=pthread_sigmask(SIG_SETMASK,&old,NULL)==0;
    if(!restored)p->uncertain=true;
    if(child<0)goto out;
    p->child=child;close(go[0]);go[0]=-1;close(err[1]);err[1]=-1;close(nullfd);nullfd=-1;
    group=restored&&reaper(p,e)&&(setpgid(child,child)==0||getpgid(child)==child)&&getpgid(child)==child;
    attached=group&&reaper(p,e)&&p->op.attach_parked(p->op.context,child,p->id,e);
    int gate_state=-1;
    if(attached&&reaper(p,e)&&active(cancel)&&runtime(p,e)&&absent(p)){
        gate_state=running(p,e);if(gate_state==1)released=safe_release(p,go[1]);
        else if(gate_state<0)p->uncertain=true;
    }else if(attached)p->uncertain=true;
    p->exec_released=released;
    close(go[1]);go[1]=-1;
    siginfo_t info;int64_t end=start+(int64_t)p->rt.timeout_ms;
    while(released){
        int64_t now=ms();if(now<0||!active(cancel)||!reaper(p,e)){p->uncertain=true;break;}
        if(now>=end){*message="login timed out";break;}
        int run=running(p,e);if(run==0){*state="canceled";*message="login canceled";break;}
        if(run<0){*message="login state unavailable";p->uncertain=true;break;}
        if(!peek(child,&info)){*message="SAU login process failed";break;}
        if(info.si_pid==child){peeked=true;break;}pause100();
    }
    /* Reserve exact child via WNOWAIT until the owned group is stopped. */
    if(!reaper(p,e)||!peek(child,&info)){p->uncertain=true;goto out;}
    if(attached&&group&&getpgid(child)==child){if(kill(-child,SIGKILL)!=0&&errno!=ESRCH)p->uncertain=true;}
    else if(!released){if(info.si_pid!=child&&kill(child,SIGKILL)!=0&&errno!=ESRCH)p->uncertain=true;}
    else p->uncertain=true;
    int status=0;int64_t cleanup=ms();
    if(cleanup<0||cleanup>INT64_MAX-5000){p->uncertain=true;goto out;}
    for(;;){
        if(!reaper(p,e)){p->uncertain=true;goto out;}
        pid_t got=waitpid(child,&status,WNOHANG);if(got==child){p->child=0;break;}
        if((got<0&&errno!=EINTR)||ms()<0||ms()>=cleanup+5000){p->uncertain=true;goto out;}pause100();
    }
    unsigned char marker=0;ssize_t n;do{n=read(err[0],&marker,1);}while(n<0&&errno==EINTR);
    if(p->uncertain||!reaper(p,e)||!p->op.prove_terminal(p->op.context,child,p->id,e)||n<0||n>1||(n==1&&marker!=1)){p->uncertain=true;goto out;}
    p->op.release_reaper(p->op.context,p->reaper);p->reaper=NULL;p->terminal=true;
    if(!released&&gate_state==0){*state="canceled";*message="login canceled";}
    else if(!released||n==1){*state="failed";*message="SAU login process could not start";}
    else if(peeked){if(WIFEXITED(status)&&WEXITSTATUS(status)==0){*state="succeeded";*message="login succeeded and account was saved";}
        else {*state="failed";*message="SAU login failed";}}
    ok=true;
out:
    for(size_t i=0;i<2;i++){if(go[i]>=0)close(go[i]);if(err[i]>=0)close(err[i]);}
    if(nullfd>=0)close(nullfd);
    if(!ok&&!p->uncertain&&!p->child){if(p->reaper){p->op.release_reaper(p->op.context,p->reaper);p->reaper=NULL;}p->terminal=true;ok=true;}
    return ok;
}
static bool cookie_proof(vr_sau_login_process *p,struct stat *s,vr_error *e){
    return p->terminal&&p->exec_released&&runtime(p,e)&&fstatat(p->rt.cookies_fd,p->leaf,s,AT_SYMLINK_NOFOLLOW)==0&&S_ISREG(s->st_mode)&&
        s->st_uid==geteuid()&&s->st_nlink==1&&(s->st_mode&0077)==0&&
        p->op.cookie_owner(p->op.context,p->id,p->rt.cookies_fd,p->leaf,s,e);
}
static bool refresh(vr_sau_login_process *p,vr_error *e){
    struct stat a,b;int fd=-1;unsigned char *bytes=NULL;bool ok=false;
    if(!cookie_proof(p,&a,e)||a.st_size<0||(uint64_t)a.st_size>STATE_MAX)goto out;
    fd=openat(p->rt.cookies_fd,p->leaf,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0||!fd_same(fd,&a,true))goto out;
    size_t size=(size_t)a.st_size,off=0;bytes=malloc(size?size:1);if(!bytes)goto out;
    while(off<size){ssize_t n=read(fd,bytes+off,size-off);if(n<0&&errno==EINTR)continue;if(n<=0)break;off+=(size_t)n;}
    if(off==size&&fd_same(fd,&a,true)&&cookie_proof(p,&b,e)&&same(&a,&b,true)&&
        p->op.canonical(p->op.context,bytes,size,&p->secret,&p->secret_size,e)&&p->secret&&p->secret_size>11&&
        p->secret_size<=STATE_MAX+11U&&strnlen(p->secret,p->secret_size+1)==p->secret_size&&!memcmp(p->secret,"dbplain:v1:",11)){
        p->cookie=a;ok=true;
    }
out:if(bytes){vr_crypto_clear(bytes,(size_t)a.st_size);free(bytes);}if(fd>=0)close(fd);return ok;
}
static bool finish(vr_sau_login_process *p,const char *state,const char *message,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;char lock[180],account[37]={0};bool matches=false,busy=false;
    snprintf(lock,sizeof(lock),"videoroll:sau-account:%s:%s",p->platform,p->name);
    if(!begin(p->db,&tx,&r,e)||!query(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1,0))",1,(const char *const[]){lock},&r,e)||
       !query(tx,"SELECT id::text, CASE WHEN rotated_at IS NULL THEN ($3::jsonb->'snapshot'->'rotated_at')='null'::jsonb ELSE"
          " isfinite(rotated_at) AND rotated_at=($3::jsonb->'snapshot'->>'rotated_at')::timestamptz END,"
          " (($3::jsonb->'snapshot'->>'id')=id::text AND ($3::jsonb->'snapshot'->'is_active')=to_jsonb(is_active)"
          " AND ($3::jsonb->'snapshot'->>'check_state')=check_state),"
          " EXISTS(SELECT 1 FROM publish_jobs WHERE account_id=accounts.id AND state::text='submitting')"
          " FROM accounts WHERE platform::text=$1 AND name=$2 FOR UPDATE",
          3,(const char *const[]){p->platform,p->name,p->request},&r,e)||vr_db_result_rows(r)>1)goto out;
    if(vr_db_result_rows(r)==1){
        if(!good_uuid(val(r,0))||!copy(account,sizeof(account),val(r,0)))goto out;
        matches=val(r,1)&&!strcmp(val(r,1),"t")&&val(r,2)&&!strcmp(val(r,2),"t");
        busy=!val(r,3)||strcmp(val(r,3),"f");
    }else{
        yyjson_doc *d=yyjson_read(p->request,strlen(p->request),0);
        matches=d&&yyjson_is_null(yyjson_obj_get(yyjson_doc_get_root(d),"snapshot"));yyjson_doc_free(d);
    }
    if(!query(tx,"SELECT result_json->>'state' FROM operation_inbox WHERE id=$1::uuid AND runtime_engine='rust-sau-login'"
        " AND status='processing' AND attempt_count=$2::integer AND lease_owner='rust-sau-login' AND lease_until=$3::timestamptz"
        " AND lease_until>now() AND request_json=$4::jsonb FOR UPDATE",4,(const char *const[]){p->id,p->attempt,p->lease,p->request},&r,e)||
        vr_db_result_rows(r)!=1||!val(r,0))goto out;
    if(!strcmp(val(r,0),"canceling")){state="canceled";message="login canceled";}
    else if(strcmp(val(r,0),"running"))goto out;
    if(!strcmp(state,"succeeded")){
        if(!matches||busy){state="failed";message="account changed during browser login; credentials not saved";}
        else if(!p->secret){state="failed";message="SAU returned missing storage_state";}
        else {
            struct stat s;if(!cookie_proof(p,&s,e)||!same(&s,&p->cookie,true))goto out;
            if(!query(tx,"INSERT INTO accounts(id,platform,name,secrets_encrypted,rotated_at,is_active,check_state,last_checked_at,last_check_message)"
                " VALUES(gen_random_uuid(),$1::platform,$2,$3,now(),true,'valid',now(),'browser login completed') ON CONFLICT(platform,name)"
                " DO UPDATE SET secrets_encrypted=excluded.secrets_encrypted,rotated_at=now(),is_active=true,check_state='valid',"
                " last_checked_at=now(),last_check_message='browser login completed' WHERE accounts.id=$4::uuid",
                4,(const char *const[]){p->platform,p->name,p->secret,*account?account:NULL},&r,e))goto out;
            if(!one(r)){state="failed";message="account changed during browser login; credentials not saved";}
        }
    }
    if(!query(tx,"UPDATE operation_inbox SET status='completed',result_json=jsonb_build_object('state',$2::text,'message',$3::text),"
        " completed_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL WHERE id=$1::uuid",
        3,(const char *const[]){p->id,state,message},&r,e)||!one(r))goto out;
    ok=commit(&tx,e);p->committed=ok;
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static void wipe(vr_sau_login_process *p){
    if(p->secret){vr_crypto_clear(p->secret,p->secret_size);free(p->secret);p->secret=NULL;p->secret_size=0;}
}
static bool dispose(vr_sau_login_process *p,vr_error *e){
    wipe(p);
    if(!p->runtime_ready||!runtime(p,e)||!p->op.release_runtime(p->op.context,&p->rt,e))return false;
    p->runtime_ready=false;free(p->request);free(p->display_env);free(p->headless_env);free(p);return true;
}
vr_sau_login_process_result vr_sau_login_process_tick_draft(vr_db_pool *db,const vr_sau_login_process_operator *op,
    const atomic_bool *cancel,vr_sau_login_process **out,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_SAU_LOGIN_PROCESS_DRAFT) || VR_ENABLE_QUALIFIED_SAU_LOGIN_PROCESS_DRAFT != 1
    (void)db;(void)op;(void)cancel;(void)out;(void)e;return VR_LOGIN_PROCESS_HELD;
#endif
    if(!out||*out||!authorized()||!db||!active(cancel)||!op||!op->prepare||!op->release_runtime||!op->current_runtime||
        !op->claim_reaper||!op->current_reaper||!op->release_reaper||!op->attach_parked||!op->prove_terminal||!op->cookie_owner||!op->canonical)
        return VR_LOGIN_PROCESS_HELD;
    if(e)vr_error_set(e,VR_ERROR_CONFLICT,"SAU login private authority or outcome not qualified");
    vr_error private_error={0};e=&private_error;
    vr_sau_login_process *p=calloc(1,sizeof(*p));if(!p)return VR_LOGIN_PROCESS_HELD;p->op=*op;p->db=db;
    if(!load_paths(&p->paths,e)){free(p);return VR_LOGIN_PROCESS_HELD;}
    p->rt.executable_fd=p->rt.cwd_fd=p->rt.cookies_fd=p->rt.lock_fd=-1;
    /* Operator prepare failure may have unproved partial ownership; retain. */
    if(!op->prepare(op->context,&p->rt,e)){*out=p;return VR_LOGIN_PROCESS_UNKNOWN_RETAINED;}
    p->runtime_ready=true;
    const char *d=p->rt.display,*h=p->rt.douyin_headless?p->rt.douyin_headless:"true";
    if(!runtime(p,e)||p->rt.timeout_ms<1000||p->rt.timeout_ms>3600000||!safe_env(d,false)||!safe_env(h,true)||asprintf(&p->display_env,"DISPLAY=%s",d)<0||asprintf(&p->headless_env,"DOUYIN_COOKIE_AUTH_HEADLESS=%s",h)<0){
        if(!dispose(p,e)){*out=p;return VR_LOGIN_PROCESS_UNKNOWN_RETAINED;}return VR_LOGIN_PROCESS_HELD;
    }
    bool empty=false;if(!claim(p,&empty,e)){wipe(p);*out=p;return VR_LOGIN_PROCESS_UNKNOWN_RETAINED;}
    if(empty){if(!dispose(p,e)){*out=p;return VR_LOGIN_PROCESS_UNKNOWN_RETAINED;}return VR_LOGIN_PROCESS_EMPTY;}
    const char *state=NULL,*message=NULL;bool launched=launch(p,cancel,&state,&message,e);
    if(!launched||p->uncertain||!p->terminal){wipe(p);*out=p;return VR_LOGIN_PROCESS_UNKNOWN_RETAINED;}
    if(!strcmp(state,"succeeded")&&!refresh(p,e)){state="failed";message="SAU returned missing or invalid storage_state";}
    if(!finish(p,state,message,e)){wipe(p);*out=p;return VR_LOGIN_PROCESS_UNKNOWN_RETAINED;}wipe(p);
    /* Never unlink a stale/foreign file, even for confirmed failure. For an
     * exact owned generated file, recheck owner and unchanged inode before deletion. */
    if(!absent(p)){
        if(!p->exec_released){*out=p;return VR_LOGIN_PROCESS_SETTLED_RETAINED;}
        struct stat a,b;if(!cookie_proof(p,&a,e)||!cookie_proof(p,&b,e)||!same(&a,&b,true)||
            (p->cookie.st_ino&&!same(&a,&p->cookie,true))||unlinkat(p->rt.cookies_fd,p->leaf,0)!=0||!absent(p)){
            *out=p;return VR_LOGIN_PROCESS_SETTLED_RETAINED;
        }
    }
    if(!dispose(p,e)){*out=p;return VR_LOGIN_PROCESS_SETTLED_RETAINED;}return VR_LOGIN_PROCESS_SETTLED;
}
