#define _GNU_SOURCE
#include "sau_native_runtime.h"
#include "videoroll/sau_native_scheduler_draft.h"
#include "videoroll/sau_canonical_policy.h"
#include "videoroll/crypto.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int executable,cwd,cookies,lock;
    struct stat es,ds,cs,ls,net,mnt;
    pid_t owner,child;
    bool registered,claimed,reaping,namespaces_proved;
    char marker[37],session[64],completed_session[64],executable_path[PATH_MAX];
    const char *root,*cookie_path,*failure;
    unsigned login_ms,check_ms,publish_seconds;
} native_runtime;
static native_runtime *registered;
static atomic_bool stopping;
static void stop(int sig){(void)sig;atomic_store(&stopping,true);}
static bool flag(const char *key){const char *s=getenv(key);return s&&!strcmp(s,"true");}
static bool same(const struct stat *a,const struct stat *b,bool content){
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_uid==b->st_uid&&a->st_gid==b->st_gid&&
        a->st_mode==b->st_mode&&(!content||(a->st_nlink==b->st_nlink&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&
        a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec));
}
static bool pin_current(int fd,const char *path,const struct stat *s,bool content){
    struct stat a,b;return fd>=3&&!fstat(fd,&a)&&!lstat(path,&b)&&same(&a,s,content)&&same(&b,s,content);
}
static bool namespace_current(const char *path,const struct stat *s){
    struct stat a;return !stat(path,&a)&&a.st_dev==s->st_dev&&a.st_ino==s->st_ino;
}
static bool private_namespace(const char *self,const char *init,struct stat *s){
    struct stat a;return !stat(self,s)&&!stat(init,&a)&&(s->st_dev!=a.st_dev||s->st_ino!=a.st_ino);
}
/* /proc/1/ns is intentionally ptrace-protected from the service UID on
 * normal Linux hosts. Prove both namespaces BEFORE dropping privilege,
 * rather than silently treating EACCES or two symlink inodes as isolation.
 * The bootstrap opens no database/credential/media and keeps no root caps. */
static bool bootstrap(native_runtime *r){
    r->failure="private network/mount namespace bootstrap";
    if(!private_namespace("/proc/self/ns/net","/proc/1/ns/net",&r->net)||
       !private_namespace("/proc/self/ns/mnt","/proc/1/ns/mnt",&r->mnt))return false;
    r->namespaces_proved=true;
    if(geteuid()==0){
        struct passwd *pw=getpwnam("videoroll");struct group *gr=getgrnam("videoroll");
        r->failure="irreversible service UID/GID drop";
        if(!pw||!gr||!pw->pw_uid||prctl(PR_SET_KEEPCAPS,0)||setgroups(0,NULL)||setgid(gr->gr_gid)||setuid(pw->pw_uid)||
           geteuid()!=pw->pw_uid||getegid()!=gr->gr_gid||prctl(PR_SET_DUMPABLE,1))return false;
    }
    return !prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0);
}
bool vr_sau_runtime_current(void){
    native_runtime *r=registered;struct stat lock;int subreaper=0;
    return r&&r->registered&&r->owner==getpid()&&geteuid()!=0&&
        namespace_current("/proc/self/ns/net",&r->net)&&namespace_current("/proc/self/ns/mnt",&r->mnt)&&
        pin_current(r->executable,r->executable_path,&r->es,true)&&pin_current(r->cwd,r->root,&r->ds,false)&&
        pin_current(r->cookies,r->cookie_path,&r->cs,false)&&!fstat(r->lock,&lock)&&same(&lock,&r->ls,true)&&
        !fstatat(r->cookies,".videoroll-native-check.lock",&lock,AT_SYMLINK_NOFOLLOW)&&same(&lock,&r->ls,true)&&
        !flock(r->lock,LOCK_EX|LOCK_NB)&&!prctl(PR_GET_CHILD_SUBREAPER,&subreaper)&&subreaper==1;
}
bool vr_sau_runtime_marker(const char *marker){return vr_sau_runtime_current()&&marker&&!strcmp(marker,registered->marker);}
static bool timeout(const char *key,unsigned fallback,unsigned maximum,unsigned *out){
    const char *s=getenv(key);if(!s||!*s){*out=fallback;return true;}
    for(const char *p=s;*p;p++)if(*p<'0'||*p>'9')return false;
    char *end=NULL;errno=0;unsigned long n=strtoul(s,&end,10);
    if(errno||!end||*end||!n||n>maximum)return false;
    *out=(unsigned)n;return true;
}
static bool open_directory(const char *path,int *fd,struct stat *s,uid_t uid,gid_t gid){
    if(!path||path[0]!='/')return false;
    *fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    return *fd>=3&&!fstat(*fd,s)&&S_ISDIR(s->st_mode)&&s->st_uid==uid&&s->st_gid==gid&&
        (s->st_mode&07777)==0700&&pin_current(*fd,path,s,false);
}
static bool open_runtime(native_runtime *r,const vr_config *cfg){
    r->failure="service UID/GID";
    struct passwd *pw=getpwnam("videoroll");struct group *gr=getgrnam("videoroll");
    if(!pw||!gr||!pw->pw_uid||geteuid()!=pw->pw_uid||getegid()!=gr->gr_gid)return false;
    r->owner=getpid();r->root=cfg->sau_runtime_dir;r->cookie_path=cfg->sau_cookies_dir;
    r->failure="private network/mount namespaces";
    if(!r->namespaces_proved||!namespace_current("/proc/self/ns/net",&r->net)||
        !namespace_current("/proc/self/ns/mnt",&r->mnt))return false;
    r->failure="0700 service-owned runtime directory";
    if(!open_directory(r->root,&r->cwd,&r->ds,pw->pw_uid,gr->gr_gid))return false;
    r->failure="0700 service-owned cookie directory";
    if(!open_directory(r->cookie_path,&r->cookies,&r->cs,pw->pw_uid,gr->gr_gid))return false;
    r->failure="trusted pinned executable";
    if(!vr_config_sau_executable(r->executable_path,sizeof(r->executable_path),NULL))return false;
    r->executable=open(r->executable_path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(r->executable<3||fstat(r->executable,&r->es)||!S_ISREG(r->es.st_mode)||(r->es.st_mode&0022)||
        !(r->es.st_mode&0111)||(r->es.st_uid!=0&&r->es.st_uid!=geteuid())||!pin_current(r->executable,r->executable_path,&r->es,true))return false;
    r->failure="exclusive private runtime lock";
    r->lock=openat(r->cookies,".videoroll-native-check.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(r->lock<3||fstat(r->lock,&r->ls)||!S_ISREG(r->ls.st_mode)||r->ls.st_nlink!=1||
        r->ls.st_uid!=geteuid()||(r->ls.st_mode&0077)||flock(r->lock,LOCK_EX|LOCK_NB))return false;
    r->failure="bounded operation timeouts";
    unsigned login,check;
    if(!timeout(getenv("SOCIAL_LOGIN_TIMEOUT_SECONDS")?"SOCIAL_LOGIN_TIMEOUT_SECONDS":"SAU_ACCOUNT_LOGIN_TIMEOUT_SECONDS",900,3600,&login)||
       !timeout("SAU_ACCOUNT_CHECK_TIMEOUT_SECONDS",120,600,&check)||
       !timeout(getenv("SAU_UPLOAD_TIMEOUT_SECONDS")?"SAU_UPLOAD_TIMEOUT_SECONDS":"SAU_PUBLISH_TIMEOUT_SECONDS",3600,14400,&r->publish_seconds))return false;
    r->login_ms=login*1000;r->check_ms=check*1000;
    r->failure="private actor identity";
    unsigned char id[16];if(getrandom(id,sizeof(id),0)!=(ssize_t)sizeof(id))return false;
    id[6]=(unsigned char)((id[6]&15U)|64U);id[8]=(unsigned char)((id[8]&63U)|128U);
    snprintf(r->marker,sizeof(r->marker),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        id[0],id[1],id[2],id[3],id[4],id[5],id[6],id[7],id[8],id[9],id[10],id[11],id[12],id[13],id[14],id[15]);
    r->failure="sole child subreaper";
    if(prctl(PR_SET_CHILD_SUBREAPER,1))return false;
    r->failure="pinned runtime freshness";
    r->registered=true;registered=r;return vr_sau_runtime_current();
}
static void close_runtime(native_runtime *r){
    registered=NULL;r->registered=false;
    int fds[]={r->lock,r->cookies,r->cwd,r->executable};
    for(size_t i=0;i<sizeof(fds)/sizeof(*fds);i++)if(fds[i]>=0)close(fds[i]);
}
static bool actor_claim(void *ctx,void **out,vr_error *e){
    native_runtime *r=ctx;(void)e;if(!vr_sau_runtime_current()||r!=registered||r->claimed||!out||*out)return false;
    r->claimed=true;*out=r;return true;
}
static bool actor_current(void *ctx,void *actor,vr_error *e){(void)e;return ctx==registered&&actor==ctx&&registered->claimed&&vr_sau_runtime_current();}
static bool actor_release(void *ctx,void *actor,vr_error *e){
    if(!actor_current(ctx,actor,e)||registered->reaping||registered->child)return false;
    registered->claimed=false;return true;
}
static bool login_prepare(void *ctx,vr_sau_login_runtime *out,vr_error *e){
    native_runtime *r=ctx;(void)e;if(!vr_sau_runtime_current()||ctx!=registered||r->reaping)return false;
    *out=(vr_sau_login_runtime){r->executable,r->cwd,r->cookies,r->lock,r->es,r->ds,r->cs,r->ls,r->login_ms,":99","false"};return true;
}
static bool login_current(void *ctx,const vr_sau_login_runtime *p,vr_error *e){
    native_runtime *r=ctx;(void)e;return ctx==registered&&vr_sau_runtime_current()&&p&&
        p->executable_fd==r->executable&&p->cwd_fd==r->cwd&&p->cookies_fd==r->cookies&&p->lock_fd==r->lock;
}
static bool login_release(void *ctx,vr_sau_login_runtime *p,vr_error *e){return login_current(ctx,p,e)&&!registered->reaping&&!registered->child;}
static bool check_prepare(void *ctx,vr_sau_check_runtime *out,vr_error *e){
    native_runtime *r=ctx;(void)e;if(!vr_sau_runtime_current()||ctx!=registered||r->reaping)return false;
    *out=(vr_sau_check_runtime){r->executable,r->cwd,r->cookies,r->lock,r->es,r->ds,r->cs,r->ls,r->check_ms};return true;
}
static bool check_current(void *ctx,const vr_sau_check_runtime *p,vr_error *e){
    native_runtime *r=ctx;(void)e;return ctx==registered&&vr_sau_runtime_current()&&p&&
        p->executable==r->executable&&p->cwd==r->cwd&&p->cookies==r->cookies&&p->lock==r->lock;
}
static bool check_release(void *ctx,vr_sau_check_runtime *p,vr_error *e){return check_current(ctx,p,e)&&!registered->reaping&&!registered->child;}
static bool claim_reaper(void *ctx,const char *id,void **out,vr_error *e){
    native_runtime *r=ctx;(void)e;struct sigaction sa;
    if(ctx!=registered||!vr_sau_runtime_current()||r->reaping||r->child||!id||!*id||strlen(id)>=sizeof(r->session)||
       !out||*out||sigaction(SIGCHLD,NULL,&sa)||sa.sa_handler!=SIG_DFL||(sa.sa_flags&SA_NOCLDWAIT))return false;
    strcpy(r->session,id);r->reaping=true;*out=&r->reaping;return true;
}
static bool current_reaper(void *ctx,void *proof,const char *id,vr_error *e){
    native_runtime *r=ctx;(void)e;return ctx==registered&&vr_sau_runtime_current()&&r->reaping&&proof==&r->reaping&&id&&!strcmp(id,r->session);
}
static void release_reaper(void *ctx,void *proof){
    native_runtime *r=ctx;if(ctx==registered&&proof==&r->reaping&&!r->child){r->reaping=false;r->session[0]=0;}
}
static bool attach(void *ctx,pid_t child,const char *id,vr_error *e){
    native_runtime *r=ctx;siginfo_t info={0};
    if(!current_reaper(ctx,&r->reaping,id,e)||child<=1||r->child||getpgid(child)!=child||
        waitid(P_PID,(id_t)child,&info,WEXITED|WNOHANG|WNOWAIT)||info.si_pid)return false;
    r->child=child;return true;
}
static bool terminal(void *ctx,pid_t child,const char *id,vr_error *e){
    native_runtime *r=ctx;if(!current_reaper(ctx,&r->reaping,id,e)||child!=r->child)return false;
    /* The adapter already killed the reserved leader's group and reaped it.
     * Reap only adopted children. Any live/escaped descendant keeps the
     * capability and cookie evidence held; never signal unrelated PIDs. */
    struct timespec pause={0,20000000};
    for(unsigned i=0;i<100;i++){
        pid_t p=waitpid(-1,NULL,WNOHANG);
        if(p<0&&errno==ECHILD){strcpy(r->completed_session,r->session);r->child=0;return true;}
        if(p<0&&errno!=EINTR)return false;
        if(!p)nanosleep(&pause,NULL);
    }return false;
}
static bool cookie_owner(void *ctx,const char *id,int dir,const char *leaf,const struct stat *s,vr_error *e){
    native_runtime *r=ctx;(void)e;struct stat a;
    return ctx==registered&&vr_sau_runtime_current()&&!r->child&&!r->reaping&&dir==r->cookies&&
        id&&!strcmp(id,r->completed_session)&&leaf&&!strchr(leaf,'/')&&!fstatat(dir,leaf,&a,AT_SYMLINK_NOFOLLOW)&&same(&a,s,true)&&
        S_ISREG(a.st_mode)&&a.st_uid==geteuid()&&a.st_nlink==1&&!(a.st_mode&0077);
}
static bool canonical(void *ctx,const unsigned char *s,size_t n,char **out,size_t *length,vr_error *e){
    (void)e;return ctx==registered&&vr_sau_runtime_current()&&vr_sau_native_import_secret(s,n,out,length,NULL)==VR_SAU_CANONICAL_OK;
}
static bool publish_runtime(void *ctx,const vr_sau_worker_claim_view *v,vr_sau_private_runtime *out,const atomic_bool *c,vr_error *e){
    native_runtime *r=ctx;(void)v;(void)e;if(ctx!=registered||!vr_sau_runtime_current()||(c&&atomic_load(c)))return false;
    *out=(vr_sau_private_runtime){r->executable,r->cwd,r->cookies,r->es,r->ds,r->cs};return true;
}
static void publish_release(void *ctx,vr_sau_private_runtime *p){(void)ctx;(void)p;}
static bool publish_exclusive(void *ctx,const vr_sau_worker_claim_view *v,const atomic_bool *c,vr_error *e){
    (void)v;(void)e;return ctx==registered&&vr_sau_runtime_current()&&(!c||!atomic_load(c));
}
static bool publish_claim_reaper(void *ctx,const vr_sau_worker_claim_view *v,void **p,vr_error *e){return v&&v->work&&claim_reaper(ctx,v->work->job,p,e);}
static bool publish_current_reaper(void *ctx,void *p,const vr_sau_worker_claim_view *v,vr_error *e){return v&&v->work&&current_reaper(ctx,p,v->work->job,e);}
static bool publish_attach(void *ctx,pid_t pid,const vr_sau_worker_claim_view *v,vr_error *e){return v&&v->work&&attach(ctx,pid,v->work->job,e);}
static bool publish_terminal(void *ctx,pid_t pid,const vr_sau_worker_claim_view *v,vr_error *e){return v&&v->work&&terminal(ctx,pid,v->work->job,e);}

int vr_sau_native_worker_main(bool resident){
    native_runtime rt={.executable=-1,.cwd=-1,.cookies=-1,.lock=-1};
    vr_config cfg;vr_error e={0};vr_db_pool *db=NULL;vr_sau_native_scheduler *scheduler=NULL;int status=2;
    atomic_init(&stopping,false);struct sigaction sa={.sa_handler=stop};sigemptyset(&sa.sa_mask);
    if(!flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK")||flag("VIDEOROLL_C_SAU_EXTERNAL_CHECKER")||
       flag("VIDEOROLL_C_SAU_EXTERNAL_LOGIN")||flag("VIDEOROLL_C_SAU_EXTERNAL_PUBLISHER")||
       !vr_config_load_sau_readonly(&cfg,&e)||sigaction(SIGINT,&sa,NULL)||sigaction(SIGTERM,&sa,NULL)||!bootstrap(&rt)||!open_runtime(&rt,&cfg)){
        fprintf(stderr,"SAU native worker rejected: %s\n",rt.failure?rt.failure:"native-only configuration and signal ownership");goto done;
    }
    cfg.storage_root=getenv("VIDEOROLL_V2_SAU_STORAGE_ROOT");
    if(!cfg.storage_root||!*cfg.storage_root)cfg.storage_root=getenv("VIDEOROLL_V2_STORAGE_ROOT");
    if(flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH")&&(!cfg.storage_root||cfg.storage_root[0]!='/'))goto done;
    status=1;
    if(!vr_db_pool_open(cfg.database_url,2,10,&db,&e))goto done;
    vr_db_result *proof=NULL;
    bool uds=vr_db_query_params(db,"SELECT inet_server_addr() IS NULL",0,NULL,&proof,&e)&&vr_db_result_rows(proof)==1&&
        vr_db_result_value(proof,0,0,NULL)&&!strcmp(vr_db_result_value(proof,0,0,NULL),"t");
    vr_db_result_free(proof);if(!uds){fputs("SAU native worker requires PostgreSQL Unix socket proof\n",stderr);goto done;}
    vr_sau_native_scheduler_operator op={
        .claim_runtime=actor_claim,.current_runtime=actor_current,.release_runtime=actor_release,.context=&rt,
        .login={login_prepare,login_release,login_current,claim_reaper,current_reaper,release_reaper,attach,terminal,cookie_owner,canonical,&rt},
        .check={check_prepare,check_current,check_release,claim_reaper,current_reaper,release_reaper,attach,terminal,&rt},
        .publish={publish_runtime,publish_release,publish_exclusive,publish_attach,publish_claim_reaper,publish_current_reaper,release_reaper,publish_terminal,&rt}};
    vr_sau_native_scheduler_config settings={true,flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN"),flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH"),rt.publish_seconds,rt.marker};
    if(!vr_sau_native_scheduler_new_draft(db,&cfg,&settings,&op,&scheduler,&e))goto done;
    do{
        vr_sau_native_scheduler_receipt receipt=vr_sau_native_scheduler_tick_draft(scheduler,&stopping,&e);
        if(receipt.result==VR_SAU_SCHED_RETAINED||receipt.result==VR_SAU_SCHED_HELD){fputs("SAU native execution retained; reconcile leases/cookie evidence before restart\n",stderr);goto done;}
        if(receipt.result==VR_SAU_SCHED_RETRY){fputs("SAU native tick unavailable; no execution replay\n",stderr);if(!resident)goto done;}
        if(receipt.result==VR_SAU_SCHED_WORK){fputs("SAU native operation settled\n",stdout);fflush(stdout);}
        if(resident&&receipt.wait_ms&&!atomic_load(&stopping)){
            struct timespec wait={0,(long)receipt.wait_ms*1000000};nanosleep(&wait,NULL);
        }
    }while(resident&&!atomic_load(&stopping));
    status=0;
done:
    if(scheduler&&!vr_sau_native_scheduler_close_draft(&scheduler,&e))status=1;
    if(db)vr_db_pool_close(db);
    /* Retained evidence survives on disk. The service manager must terminate
     * this dedicated worker cgroup on failure; no fresh claim is made here. */
    close_runtime(&rt);vr_crypto_clear(&e,sizeof(e));return status;
}
