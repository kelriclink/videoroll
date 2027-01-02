#define _GNU_SOURCE
#include "sau_native_runtime.h"
#include "videoroll/sau_native_scheduler_draft.h"
#include "videoroll/sau_canonical_policy.h"
#include "videoroll/crypto.h"
#include <dirent.h>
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int executable,cwd,cookies,lock;
    struct stat es,ds,cs,ls;
    pid_t owner,child;
    bool registered,claimed,reaping;
    char marker[37],session[64],completed_session[64],executable_path[PATH_MAX];
    const char *root,*cookie_path,*failure;
    unsigned login_ms,check_ms,publish_seconds;
} native_runtime;
static native_runtime *registered;
static atomic_bool stopping;
static void stop(int sig){(void)sig;atomic_store(&stopping,true);}
static bool flag(const char *key){const char *s=getenv(key);return s&&!strcmp(s,"true");}
bool vr_sau_runtime_current(void){
    native_runtime *r=registered;int subreaper=0;
    return r&&r->registered&&r->owner==getpid()&&!prctl(PR_GET_CHILD_SUBREAPER,&subreaper)&&subreaper==1;
}
bool vr_sau_runtime_marker(const char *marker){return vr_sau_runtime_current()&&marker&&!strcmp(marker,registered->marker);}
static bool timeout(const char *key,unsigned fallback,unsigned maximum,unsigned *out){
    const char *s=getenv(key);if(!s||!*s){*out=fallback;return true;}
    for(const char *p=s;*p;p++)if(*p<'0'||*p>'9')return false;
    char *end=NULL;errno=0;unsigned long n=strtoul(s,&end,10);
    if(errno||!end||*end||!n||n>maximum)return false;
    *out=(unsigned)n;return true;
}
static bool open_directory(const char *path,int *fd,struct stat *s){
    if(!path||path[0]!='/')return false;
    *fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    return *fd>=0&&!fstat(*fd,s)&&S_ISDIR(s->st_mode);
}
static bool open_runtime(native_runtime *r,const vr_config *cfg){
    r->owner=getpid();r->root=cfg->sau_runtime_dir;r->cookie_path=cfg->sau_cookies_dir;
    r->failure="runtime directory";
    if(!open_directory(r->root,&r->cwd,&r->ds))return false;
    r->failure="cookie directory";
    if(!open_directory(r->cookie_path,&r->cookies,&r->cs))return false;
    r->failure="runtime executable";
    if(!vr_config_sau_executable(r->executable_path,sizeof(r->executable_path),NULL))return false;
    r->executable=open(r->executable_path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(r->executable<0||fstat(r->executable,&r->es)||!S_ISREG(r->es.st_mode)||!(r->es.st_mode&0111))return false;
    r->failure="exclusive runtime lock";
    r->lock=openat(r->cookies,".videoroll-native-check.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(r->lock<0||fstat(r->lock,&r->ls)||!S_ISREG(r->ls.st_mode)||flock(r->lock,LOCK_EX|LOCK_NB))return false;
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
    r->failure="runtime registration";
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
    native_runtime *r=ctx;(void)s;(void)e;struct stat a;
    return ctx==registered&&vr_sau_runtime_current()&&!r->child&&!r->reaping&&dir==r->cookies&&
        id&&!strcmp(id,r->completed_session)&&leaf&&!strchr(leaf,'/')&&!fstatat(dir,leaf,&a,AT_SYMLINK_NOFOLLOW)&&
        S_ISREG(a.st_mode)&&a.st_uid==geteuid();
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
       !vr_config_load_sau_readonly(&cfg,&e)||sigaction(SIGINT,&sa,NULL)||sigaction(SIGTERM,&sa,NULL)||!open_runtime(&rt,&cfg)){
        fprintf(stderr,"SAU native worker rejected: %s\n",rt.failure?rt.failure:"native-only configuration and signal ownership");goto done;
    }
    cfg.storage_root=getenv("VIDEOROLL_V2_SAU_STORAGE_ROOT");
    if(!cfg.storage_root||!*cfg.storage_root)cfg.storage_root=getenv("VIDEOROLL_V2_STORAGE_ROOT");
    if(flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH")&&(!cfg.storage_root||cfg.storage_root[0]!='/'))goto done;
    status=1;
    if(!vr_db_pool_open(cfg.database_url,2,10,&db,&e))goto done;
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
