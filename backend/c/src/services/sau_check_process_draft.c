#define _GNU_SOURCE
#include "videoroll/sau_check_process_draft.h"
#include "videoroll/secret_compat.h"
#include "videoroll/crypto.h"
#include "videoroll/config.h"
#include "sau_process_bridge_internal.h"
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
#define ENCODED_MAX (2U*STATE_MAX+11U)
struct vr_sau_check_process {
    vr_sau_check_process_operator op;vr_sau_check_runtime rt;vr_db_pool *db;
    struct sau_paths paths;
    char operation[37],account[37],platform[16],name[65],leaf[100],attempt[24],lease[96],rotation[96];
    char *old,*new_secret;size_t old_n,new_n;
    bool have_rotation,runtime_ready,uncertain,created,ready,terminal,committed,refreshed;
    int cookie;struct stat ks;pid_t child;void *reaper;
};
static bool authority(void){return vr_sau_runtime_current();}
static bool active(const atomic_bool *c){return !c||!atomic_load(c);}
static bool platform(const char *s){return s&&(!strcmp(s,"douyin")||!strcmp(s,"xiaohongshu")||!strcmp(s,"kuaishou"));}
static bool name(const char *s){
    if(!s||!*s||strlen(s)>64)return false;
    for(size_t i=0;s[i];i++){unsigned char c=(unsigned char)s[i];
        bool a=(c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');if(!a&&(!i||(c!='-'&&c!='_'&&c!='.')))return false;}
    return true;
}
static bool uuid(const char *s){
    if(!s||strlen(s)!=36)return false;
    for(size_t i=0;i<36;i++){char c=s[i];if(i==8||i==13||i==18||i==23){if(c!='-')return false;}else if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;}
    return true;
}
static bool copy(char *d,size_t cap,const char *s){if(!s||!*s||strlen(s)>=cap)return false;memcpy(d,s,strlen(s)+1);return true;}
static bool private_ns(void){
#ifdef VR_SAU_NATIVE_RUNTIME
    return vr_sau_runtime_current();
#else
    struct stat a,b;return stat("/proc/self/ns/mnt",&a)==0&&stat("/proc/1/ns/mnt",&b)==0&&(a.st_dev!=b.st_dev||a.st_ino!=b.st_ino)&&
        stat("/proc/self/ns/net",&a)==0&&stat("/proc/1/ns/net",&b)==0&&(a.st_dev!=b.st_dev||a.st_ino!=b.st_ino);
#endif
}
static bool same(const struct stat *a,const struct stat *b,bool reg,bool content){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&a->st_mode==b->st_mode&&(!reg||a->st_nlink==b->st_nlink)&&
        (reg?S_ISREG(a->st_mode):S_ISDIR(a->st_mode))&&(!content||(a->st_size==b->st_size&&a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec&&a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec));
}
static bool fd_same(int fd,const struct stat *s,bool reg,bool content){struct stat a;return fd>=3&&fstat(fd,&a)==0&&same(&a,s,reg,content);}
static bool path_same(const char *path,const struct stat *s,bool reg,bool content){struct stat a;return lstat(path,&a)==0&&same(&a,s,reg,content);}
static bool runtime(vr_sau_check_process *p,vr_error *e){
    vr_sau_check_runtime *r=&p->rt;struct stat a;
    return private_ns()&&p->op.current_runtime(p->op.context,r,e)&&fd_same(r->executable,&r->es,true,true)&&path_same(p->paths.executable,&r->es,true,true)&&
        fd_same(r->cwd,&r->ds,false,false)&&directory_path_same(p->paths.root,&r->ds)&&fd_same(r->cookies,&r->cs,false,false)&&directory_path_same(p->paths.cookies,&r->cs)&&
        fd_same(r->lock,&r->ls,true,true)&&fstatat(r->cookies,".videoroll-native-check.lock",&a,AT_SYMLINK_NOFOLLOW)==0&&same(&a,&r->ls,true,true)&&
        r->cs.st_uid==geteuid()&&!(r->cs.st_mode&0077)&&r->ls.st_uid==geteuid()&&r->ls.st_nlink==1;
}
static bool q(vr_db_transaction *tx,const char *sql,int n,const char *const args[],vr_db_result **r,vr_error *e){vr_db_result_free(*r);*r=NULL;return vr_db_transaction_query(tx,sql,n,args,r,e);}
static bool begin(vr_db_pool *db,vr_db_transaction **tx,vr_db_result **r,vr_error *e){return vr_db_transaction_begin(db,tx,e)&&q(*tx,"SET LOCAL statement_timeout='3s'",0,NULL,r,e);}
static bool commit(vr_db_transaction **tx,vr_error *e){vr_db_transaction *t=*tx;*tx=NULL;return vr_db_transaction_commit(t,e);}
static bool affected(vr_db_result *r,unsigned long *rows){return vr_db_result_affected_rows(r,rows);}
static bool one(vr_db_result *r){unsigned long n=0;return affected(r,&n)&&n==1;}
static const char *v(vr_db_result *r,size_t c){return vr_db_result_value(r,0,c,NULL);}
static bool claim(vr_sau_check_process *p,bool *empty,bool *skipped,const atomic_bool *cancel,vr_error *e){
    vr_db_result *r=NULL;vr_db_transaction *tx=NULL;bool ok=false,eligible=false;
    *empty=*skipped=false;
    if(!active(cancel)||!vr_db_query_params(p->db,"SELECT id::text,request_json->>'account_id' FROM operation_inbox WHERE runtime_engine='rust-sau-check' AND status='pending' ORDER BY created_at,id LIMIT 1",0,NULL,&r,e))goto out;
    if(!vr_db_result_rows(r)){*empty=true;ok=true;goto out;}
    if(vr_db_result_rows(r)!=1||!uuid(v(r,0))||!uuid(v(r,1))||!copy(p->operation,sizeof(p->operation),v(r,0))||!copy(p->account,sizeof(p->account),v(r,1)))goto out;
    if(!begin(p->db,&tx,&r,e)||!q(tx,
        "SELECT platform::text,name,is_active,check_state,CASE WHEN rotated_at IS NULL OR isfinite(rotated_at) THEN rotated_at::text END,"
        " rotated_at IS NULL FROM accounts WHERE id=$1::uuid FOR UPDATE",
        1,(const char *const[]){p->account},&r,e)||vr_db_result_rows(r)>1)goto out;
    if(vr_db_result_rows(r)==1){
        const char *pl=v(r,0),*n=v(r,1),*a=v(r,2),*s=v(r,3),*rot=v(r,4),*null=v(r,5);
        eligible=platform(pl)&&a&&!strcmp(a,"t")&&s&&!strcmp(s,"queued");
        if(eligible){
            if(!name(n)||!copy(p->name,sizeof(p->name),n)||!copy(p->platform,sizeof(p->platform),pl)||!null)goto out;
            p->have_rotation=!strcmp(null,"f");if(p->have_rotation&&!copy(p->rotation,sizeof(p->rotation),rot))goto out;
        }
    }
    if(!q(tx,"SELECT status,request_json->>'account_id' FROM operation_inbox WHERE id=$1::uuid AND runtime_engine='rust-sau-check' FOR UPDATE",
        1,(const char *const[]){p->operation},&r,e))goto out;
    if(vr_db_result_rows(r)==0||(vr_db_result_rows(r)==1&&v(r,0)&&strcmp(v(r,0),"pending"))){*empty=true;ok=true;goto out;}
    if(vr_db_result_rows(r)!=1||!v(r,0)||!v(r,1)||strcmp(v(r,1),p->account))goto out;
    if(!active(cancel))goto out;
    if(!eligible){
        if(!q(tx,"UPDATE operation_inbox SET status='completed',result_json='{\"status\":\"skipped\"}'::jsonb,completed_at=now(),updated_at=now() WHERE id=$1::uuid",
            1,(const char *const[]){p->operation},&r,e)||!one(r))goto out;
        *skipped=true;ok=active(cancel)&&commit(&tx,e);goto out;
    }
    /* Original account_busy: same-name pending/processing login or submitting publication. */
    if(!q(tx,"SELECT NOT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status IN ('pending','processing')"
        " AND request_json->>'platform'=$2 AND request_json->>'account_name'=$3) AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE account_id=$1::uuid AND state::text='submitting')",
        3,(const char *const[]){p->account,p->platform,p->name},&r,e)||vr_db_result_rows(r)!=1||!v(r,0)||strcmp(v(r,0),"t"))goto out;
    if(!q(tx,"SELECT CASE WHEN octet_length(secrets_encrypted)<=$2::integer THEN secrets_encrypted END FROM accounts WHERE id=$1::uuid",
        2,(const char *const[]){p->account,"2097163"},&r,e)||vr_db_result_rows(r)!=1||!v(r,0))goto out;
    p->old_n=strlen(v(r,0));p->old=strdup(v(r,0));if(!p->old)goto out;
    if(!q(tx,"UPDATE accounts SET check_state='checking',last_check_message=NULL WHERE id=$1::uuid",1,(const char *const[]){p->account},&r,e)||!one(r))goto out;
    char secs[24];snprintf(secs,sizeof(secs),"%u",p->rt.timeout_ms/1000U+60U);
    if(!q(tx,"UPDATE operation_inbox SET status='processing',attempt_count=attempt_count+1,lease_owner='rust-sau-check',"
        " lease_until=now()+($2::bigint*interval '1 second'),heartbeat_at=now(),updated_at=now() WHERE id=$1::uuid RETURNING attempt_count::text,lease_until::text",
        2,(const char *const[]){p->operation,secs},&r,e)||vr_db_result_rows(r)!=1||!copy(p->attempt,sizeof(p->attempt),v(r,0))||!copy(p->lease,sizeof(p->lease),v(r,1)))goto out;
    snprintf(p->leaf,sizeof(p->leaf),"%s_%s.json",p->platform,p->name);ok=active(cancel)&&commit(&tx,e);
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static bool current(vr_sau_check_process *p,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_query_params(p->db,"SELECT EXISTS(SELECT 1 FROM operation_inbox i JOIN accounts a ON a.id=$2::uuid"
        " WHERE i.id=$1::uuid AND i.runtime_engine='rust-sau-check' AND i.status='processing' AND i.lease_owner='rust-sau-check'"
        " AND i.attempt_count=$3::integer AND i.lease_until=$4::timestamptz AND i.lease_until>now() AND i.request_json->>'account_id'=($2::uuid)::text"
        " AND a.platform::text=$5 AND a.name=$6 AND a.is_active AND a.check_state='checking'"
        " AND a.rotated_at IS NOT DISTINCT FROM $7::timestamptz AND a.secrets_encrypted=$8)",
        8,(const char *const[]){p->operation,p->account,p->attempt,p->lease,p->platform,p->name,p->have_rotation?p->rotation:NULL,p->old},&r,e)&&vr_db_result_rows(r)==1&&v(r,0)&&!strcmp(v(r,0),"t");
    vr_db_result_free(r);return ok;
}
static bool cookie_identity(vr_sau_check_process *p,struct stat *a,vr_error *e){
    struct stat x;return p->created&&runtime(p,e)&&fstat(p->cookie,a)==0&&same(a,&p->ks,true,false)&&
        fstatat(p->rt.cookies,p->leaf,&x,AT_SYMLINK_NOFOLLOW)==0&&same(&x,a,true,true)&&a->st_uid==geteuid()&&a->st_nlink==1&&!(a->st_mode&0077);
}
static bool write_state(void *ctx,const char *state,size_t n,vr_error *e){
    vr_sau_check_process *p=ctx;
    if(!state||!n||n>ENCODED_MAX||memchr(state,0,n)||p->created||!runtime(p,e)||!current(p,e))return false;
    p->cookie=openat(p->rt.cookies,p->leaf,O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(p->cookie<0)return false;
    p->created=true;
    if(fstat(p->cookie,&p->ks)!=0||!S_ISREG(p->ks.st_mode)||p->ks.st_uid!=geteuid()||p->ks.st_nlink!=1||(p->ks.st_mode&0077)){p->uncertain=true;return false;}
    size_t off=0;while(off<n){ssize_t k=write(p->cookie,state+off,n-off);if(k<0&&errno==EINTR)continue;if(k<=0)break;off+=(size_t)k;}
    struct stat a;if(off!=n||fsync(p->cookie)!=0||!cookie_identity(p,&a,e)||a.st_size!=(off_t)n)return false;
    p->ready=true;return true;
}
static bool materialize(vr_sau_check_process *p,vr_error *e){
    char *raw=NULL;size_t n=0;
    bool ok=vr_secret_compat_decode(p->old,p->old_n,&raw,&n,e)&&raw&&n&&
        vr_sau_canonical_process_consume_private((const unsigned char*)raw,n,write_state,p,e)&&p->ready;
    vr_secret_compat_free(raw,n);return ok;
}
static bool refresh_copy(void *ctx,const char *state,size_t n,vr_error *e){
    vr_sau_check_process *p=ctx;(void)e;
    if(!state||!n||n>ENCODED_MAX-11U||memchr(state,0,n)||p->new_secret)return false;
    p->new_secret=malloc(n+12U);if(!p->new_secret)return false;
    memcpy(p->new_secret,"dbplain:v1:",11);memcpy(p->new_secret+11,state,n);p->new_secret[n+11]=0;p->new_n=n+11;return true;
}
static bool refresh(vr_sau_check_process *p,vr_error *e){
    struct stat a,b;if(!p->terminal||!cookie_identity(p,&a,e)||a.st_size<0||(uint64_t)a.st_size>STATE_MAX)return false;
    size_t n=(size_t)a.st_size,off=0;unsigned char *bytes=malloc(n?n:1);if(!bytes)return false;
    while(off<n){ssize_t k=pread(p->cookie,bytes+off,n-off,(off_t)off);if(k<0&&errno==EINTR)continue;if(k<=0)break;off+=(size_t)k;}
    bool ok=off==n&&cookie_identity(p,&b,e)&&same(&a,&b,true,true)&&vr_sau_canonical_process_consume_private(bytes,n,refresh_copy,p,e)&&p->new_secret;
    if(ok){p->ks=a;p->refreshed=true;}vr_crypto_clear(bytes,n);free(bytes);return ok;
}
static int64_t ms(void){struct timespec t;return clock_gettime(CLOCK_MONOTONIC,&t)==0?(int64_t)t.tv_sec*1000+t.tv_nsec/1000000:-1;}
static void pause20(void){struct timespec t={0,20000000L};(void)nanosleep(&t,NULL);}
static bool reaper(vr_sau_check_process *p,vr_error *e){
    struct sigaction a;return p->reaper&&private_ns()&&sigaction(SIGCHLD,NULL,&a)==0&&a.sa_handler==SIG_DFL&&!(a.sa_flags&SA_NOCLDWAIT)&&
        p->op.current_reaper(p->op.context,p->reaper,p->operation,e);
}
static bool peek(pid_t child,siginfo_t *i){memset(i,0,sizeof(*i));int rc;do{rc=waitid(P_PID,(id_t)child,i,WEXITED|WNOHANG|WNOWAIT);}while(rc<0&&errno==EINTR);return rc==0;}
static void failure(int fd){unsigned char c=1;(void)write(fd,&c,1);_exit(127);}
static void execute(vr_sau_check_process *p,int gate,int err,int nullfd,pid_t parent){
    struct sigaction reset={0};reset.sa_handler=SIG_DFL;sigemptyset(&reset.sa_mask);
    for(int s=1;s<NSIG;s++)if(s!=SIGKILL&&s!=SIGSTOP&&sigaction(s,&reset,NULL)!=0&&errno!=EINVAL)failure(err);
    if(setpgid(0,0)!=0||prctl(PR_SET_PDEATHSIG,SIGKILL)!=0||getppid()!=parent||prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)!=0||
        fchdir(p->rt.cwd)!=0||dup2(nullfd,0)<0||dup2(nullfd,1)<0||dup2(nullfd,2)<0)failure(err);
    umask(0077);unsigned char b=0;ssize_t n;do{n=read(gate,&b,1);}while(n<0&&errno==EINTR);
    if(n!=1||b!=0x5a||getppid()!=parent)failure(err);
#ifdef SYS_close_range
    if(syscall(SYS_close_range,3U,~0U,4U)!=0)failure(err);
#else
    failure(err);
#endif
    if(fcntl(p->rt.executable,F_SETFD,0)!=0)failure(err);
    sigset_t empty;sigemptyset(&empty);if(sigprocmask(SIG_SETMASK,&empty,NULL)!=0)failure(err);
    char *const argv[]={p->paths.executable,p->platform,"check","--account",p->name,NULL};
    char *const env[]={p->paths.path_env,p->paths.home_env,p->paths.cookies_env,p->paths.python_env,"DISPLAY=:99","LANG=C.UTF-8","PYTHONDONTWRITEBYTECODE=1",NULL};
#ifdef SYS_execveat
    syscall(SYS_execveat,p->rt.executable,"",argv,env,AT_EMPTY_PATH);
#endif
    failure(err);
}
static bool release(vr_sau_check_process *p,int fd){
    sigset_t sig,old,pending;sigemptyset(&sig);sigaddset(&sig,SIGPIPE);
    if(pthread_sigmask(SIG_BLOCK,&sig,&old)!=0)return false;
    if(sigpending(&pending)!=0){if(pthread_sigmask(SIG_SETMASK,&old,NULL)!=0)p->uncertain=true;return false;}
    bool was=sigismember(&pending,SIGPIPE)==1;unsigned char b=0x5a;ssize_t n;
    do{n=write(fd,&b,1);}while(n<0&&errno==EINTR);
    if(n<0&&errno==EPIPE&&!was){struct timespec zero={0};(void)sigtimedwait(&sig,NULL,&zero);}
    if(pthread_sigmask(SIG_SETMASK,&old,NULL)!=0)p->uncertain=true;return n==1;
}
static bool launch(vr_sau_check_process *p,const atomic_bool *cancel,const char **state,const char **message,vr_error *e){
    int go[2]={-1,-1},err[2]={-1,-1},nullfd=-1;bool ok=false,released=false,group=false,attached=false,timed_out=false,peeked=false;
    struct stat a;int64_t start=ms();*state="error";*message="SAU check process could not start";
    if(!active(cancel)||!cookie_identity(p,&a,e)||!current(p,e)){p->uncertain=true;goto out;}
    if(start<0||start>INT64_MAX-(int64_t)p->rt.timeout_ms-10000||pipe2(go,O_CLOEXEC)!=0||pipe2(err,O_CLOEXEC|O_NONBLOCK)!=0||
       (nullfd=open("/dev/null",O_RDWR|O_CLOEXEC|O_NOFOLLOW))<0)goto out;
    if(fstat(nullfd,&a)!=0||!S_ISCHR(a.st_mode)||major(a.st_rdev)!=1||minor(a.st_rdev)!=3)goto out;
    if(!p->op.claim_reaper(p->op.context,p->operation,&p->reaper,e)||!reaper(p,e)){p->uncertain=true;goto out;}
    sigset_t all,old;sigfillset(&all);if(pthread_sigmask(SIG_SETMASK,&all,&old)!=0){p->uncertain=true;goto out;}
    pid_t parent=getpid(),child=_Fork();
    if(child==0){close(go[1]);close(err[0]);execute(p,go[0],err[1],nullfd,parent);}
    bool restored=pthread_sigmask(SIG_SETMASK,&old,NULL)==0;if(!restored)p->uncertain=true;if(child<0)goto out;
    p->child=child;close(go[0]);go[0]=-1;close(err[1]);err[1]=-1;close(nullfd);nullfd=-1;
    group=restored&&reaper(p,e)&&(setpgid(child,child)==0||getpgid(child)==child)&&getpgid(child)==child;
    attached=group&&reaper(p,e)&&p->op.attach_parked(p->op.context,child,p->operation,e);
    if(attached&&reaper(p,e)&&active(cancel)&&cookie_identity(p,&a,e)&&current(p,e))released=release(p,go[1]);
    close(go[1]);go[1]=-1;siginfo_t info;int64_t end=start+(int64_t)p->rt.timeout_ms;
    while(released){
        int64_t now=ms();if(now<0||!active(cancel)||!reaper(p,e)){p->uncertain=true;break;}
        if(!peek(child,&info)){p->uncertain=true;break;}if(info.si_pid==child){peeked=true;break;}
        if(now>=end){timed_out=true;break;}pause20();
    }
    if(!reaper(p,e)||!peek(child,&info)){p->uncertain=true;goto out;}
    if(attached&&group&&getpgid(child)==child){if(kill(-child,SIGKILL)!=0&&errno!=ESRCH)p->uncertain=true;}
    else if(!released){if(info.si_pid!=child&&kill(child,SIGKILL)!=0&&errno!=ESRCH)p->uncertain=true;}
    else p->uncertain=true;
    int status=0;int64_t clean=ms();if(clean<0||clean>INT64_MAX-5000){p->uncertain=true;goto out;}
    for(;;){
        if(!reaper(p,e)){p->uncertain=true;goto out;}pid_t got=waitpid(child,&status,WNOHANG);
        if(got==child){p->child=0;break;}if((got<0&&errno!=EINTR)||ms()<0||ms()>=clean+5000){p->uncertain=true;goto out;}pause20();
    }
    unsigned char marker=0;ssize_t n;do{n=read(err[0],&marker,1);}while(n<0&&errno==EINTR);
    if(p->uncertain||!reaper(p,e)||!p->op.prove_terminal(p->op.context,child,p->operation,e)||n<0||n>1||(n==1&&marker!=1)){p->uncertain=true;goto out;}
    p->op.release_reaper(p->op.context,p->reaper);p->reaper=NULL;p->terminal=true;
    if(released&&n==0){
        if(timed_out){*state="invalid";*message="SAU check timed out";}
        else if(peeked&&WIFEXITED(status)&&WEXITSTATUS(status)==0){*state="valid";*message="cookie valid";}
        else if(peeked){*state="invalid";*message="SAU check failed";}
        else {*state="error";*message="SAU check process failed";}
    }ok=true;
out:for(size_t i=0;i<2;i++){if(go[i]>=0)close(go[i]);if(err[i]>=0)close(err[i]);}if(nullfd>=0)close(nullfd);
    if(!ok&&!p->uncertain&&!p->child){if(p->reaper){p->op.release_reaper(p->op.context,p->reaper);p->reaper=NULL;}p->terminal=true;ok=true;}
    return ok;
}
static bool settle(vr_sau_check_process *p,const char *state,const char *message,vr_error *e){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false;unsigned long changed=0;
    if(!begin(p->db,&tx,&r,e)||!q(tx,"SELECT id FROM accounts WHERE id=$1::uuid FOR UPDATE",1,(const char *const[]){p->account},&r,e)||vr_db_result_rows(r)>1||
       !q(tx,"UPDATE operation_inbox SET status='completed',result_json=jsonb_build_object('status',$5::text),completed_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL"
        " WHERE id=$1::uuid AND runtime_engine='rust-sau-check' AND status='processing' AND lease_owner='rust-sau-check'"
        " AND attempt_count=$2::integer AND lease_until=$3::timestamptz AND lease_until>now() AND request_json->>'account_id'=$4",
        5,(const char *const[]){p->operation,p->attempt,p->lease,p->account,state},&r,e)||!one(r))goto out;
    const char *replacement=NULL;
    if(!strcmp(state,"valid")){
        struct stat a;if(!p->new_secret||!cookie_identity(p,&a,e)||!same(&a,&p->ks,true,true))goto out;replacement=p->new_secret;
    }
    if(!q(tx,"UPDATE accounts SET check_state=$2,last_checked_at=now(),last_check_message=$3,secrets_encrypted=COALESCE($4,secrets_encrypted)"
        " WHERE id=$1::uuid AND is_active AND check_state='checking' AND rotated_at IS NOT DISTINCT FROM $5::timestamptz AND secrets_encrypted=$6",
        6,(const char *const[]){p->account,state,message,replacement,p->have_rotation?p->rotation:NULL,p->old},&r,e)||!affected(r,&changed)||changed>1)goto out;
    ok=commit(&tx,e);p->committed=ok;
out:vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return ok;
}
static void wipe(vr_sau_check_process *p){vr_secret_compat_free(p->old,p->old_n);p->old=NULL;p->old_n=0;vr_secret_compat_free(p->new_secret,p->new_n);p->new_secret=NULL;p->new_n=0;}
static bool dispose(vr_sau_check_process *p,vr_error *e){
    wipe(p);if(!p->runtime_ready||!runtime(p,e)||!p->op.release_runtime(p->op.context,&p->rt,e))return false;
    p->runtime_ready=false;if(p->cookie>=0)close(p->cookie);free(p);return true;
}
vr_sau_check_process_result vr_sau_check_process_tick_draft(vr_db_pool *db,const vr_sau_check_process_operator *op,const atomic_bool *cancel,vr_sau_check_process **out,vr_error *e){
#if !defined(VR_ENABLE_QUALIFIED_SAU_CHECK_PROCESS_DRAFT) || VR_ENABLE_QUALIFIED_SAU_CHECK_PROCESS_DRAFT != 1
    (void)db;(void)op;(void)cancel;(void)out;(void)e;return VR_SAU_CHECK_HELD;
#endif
    if(!out||*out||!authority()||!db||!active(cancel)||!op||!op->prepare||!op->current_runtime||!op->release_runtime||!op->claim_reaper||
        !op->current_reaper||!op->release_reaper||!op->attach_parked||!op->prove_terminal)return VR_SAU_CHECK_HELD;
    if(e)vr_error_set(e,VR_ERROR_CONFLICT,"SAU check private outcome not qualified");
    vr_error hidden={0};e=&hidden;
    vr_sau_check_process *p=calloc(1,sizeof(*p));if(!p)return VR_SAU_CHECK_HELD;p->op=*op;p->db=db;p->cookie=-1;
    if(!load_paths(&p->paths,e)){free(p);return VR_SAU_CHECK_HELD;}
    p->rt.executable=p->rt.cwd=p->rt.cookies=p->rt.lock=-1;
    if(!op->prepare(op->context,&p->rt,e)){*out=p;return VR_SAU_CHECK_UNKNOWN_RETAINED;}
    p->runtime_ready=true;
    if(!runtime(p,e)||p->rt.timeout_ms<1000||p->rt.timeout_ms>600000){if(!dispose(p,e)){*out=p;return VR_SAU_CHECK_UNKNOWN_RETAINED;}return VR_SAU_CHECK_HELD;}
    bool empty=false,skipped=false;if(!claim(p,&empty,&skipped,cancel,e)){wipe(p);*out=p;return VR_SAU_CHECK_UNKNOWN_RETAINED;}
    if(empty||skipped){if(!dispose(p,e)){*out=p;return skipped?VR_SAU_CHECK_SETTLED_RETAINED:VR_SAU_CHECK_UNKNOWN_RETAINED;}return empty?VR_SAU_CHECK_EMPTY:VR_SAU_CHECK_SKIPPED;}
    if(!active(cancel)){wipe(p);*out=p;return VR_SAU_CHECK_UNKNOWN_RETAINED;}
    const char *state="error",*message="SAU state unavailable; check credentials or stale cookie file";
    if(materialize(p,e)){
        if(!launch(p,cancel,&state,&message,e)||p->uncertain||!p->terminal){wipe(p);*out=p;return VR_SAU_CHECK_UNKNOWN_RETAINED;}
        if(!strcmp(state,"valid")&&!refresh(p,e)){state="error";message="SAU returned invalid storage_state";}
    }else if(p->uncertain){wipe(p);*out=p;return VR_SAU_CHECK_UNKNOWN_RETAINED;}
    else p->terminal=true;
    if(!settle(p,state,message,e)){wipe(p);*out=p;return VR_SAU_CHECK_UNKNOWN_RETAINED;}wipe(p);
    if(p->created){
        struct stat a;if(!cookie_identity(p,&a,e)||(p->refreshed&&!same(&a,&p->ks,true,true))||unlinkat(p->rt.cookies,p->leaf,0)!=0){*out=p;return VR_SAU_CHECK_SETTLED_RETAINED;}
        if(fstatat(p->rt.cookies,p->leaf,&a,AT_SYMLINK_NOFOLLOW)==0||errno!=ENOENT){*out=p;return VR_SAU_CHECK_SETTLED_RETAINED;}
    }
    if(!dispose(p,e)){*out=p;return VR_SAU_CHECK_SETTLED_RETAINED;}return VR_SAU_CHECK_SETTLED;
}
