#define _GNU_SOURCE
#include "videoroll/sau_check_worker.h"
#include "videoroll/config.h"
#include "videoroll/db.h"
#include "videoroll/sau_canonical_policy.h"
#include "videoroll/secret_compat.h"
#include "videoroll/crypto.h"
#include "sau_native_runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STATE_MAX (1024U*1024U)
#define PREFIX 11U
#define ACCOUNT_ID "request_json->>'account_id'"
#define UUID_RE "'^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'"
#define ENGINE "runtime_engine='rust-sau-check'"
#define INTERRUPTED "SAU check interrupted; verify stale cookie file before retry"

typedef struct {
    int cwd,cookies,lock;
    char *root,*exe,*python,*home,*display,*xauthority;
    unsigned seconds;
} runtime;

static volatile sig_atomic_t stopping;
static void stop(int signal_number) { (void)signal_number; stopping=1; }
static bool flag(const char *key) { const char *s=getenv(key);return s&&!strcmp(s,"true"); }
static const char *col(vr_db_result *r,size_t n) {return vr_db_result_value(r,0,n,NULL);}
static bool same(const char *a,const char *b) {return a&&b&&!strcmp(a,b);}

static bool query(vr_db_transaction *tx,const char *sql,int n,const char *const p[],vr_db_result **r,vr_error *e) {
    vr_db_result_free(*r);*r=NULL;
    return vr_db_transaction_query(tx,sql,n,p,r,e);
}

static bool begin(vr_db_pool *pool,vr_db_transaction **tx,vr_db_result **r,vr_error *e) {
    return vr_db_transaction_begin(pool,tx,e)&&
        query(*tx,"SELECT set_config('statement_timeout','3s',true),set_config('synchronous_commit','on',true),"
            " set_config('log_parameter_max_length','0',true),set_config('log_parameter_max_length_on_error','0',true)",0,NULL,r,e);
}

static bool commit(vr_db_transaction **tx,vr_error *e) {
    vr_db_transaction *t=*tx;*tx=NULL;return vr_db_transaction_commit(t,e);
}

static bool open_runtime(runtime *rt) {
    const char *exe=getenv("SAU_EXECUTABLE"),*root=getenv("SAU_RUNTIME_DIR"),*cookies=getenv("SAU_COOKIES_DIR");
    const char *seconds=getenv("SAU_ACCOUNT_CHECK_TIMEOUT_SECONDS"),*home=getenv("HOME");
    struct stat d,c,l,x;
    if(geteuid()==0||!exe||*exe!='/'||!root||*root!='/'||!home||*home!='/')return false;
    rt->seconds=120;
    if(seconds){
        char *end=NULL;errno=0;
        unsigned long n=strtoul(seconds,&end,10);
        if(errno||end==seconds||*end||n<1||n>600)return false;
        rt->seconds=(unsigned)n;
    }
    rt->root=realpath(root,NULL);rt->exe=realpath(exe,NULL);
    if(!rt->root||!rt->exe||stat(rt->exe,&x)||!S_ISREG(x.st_mode)||(x.st_mode&0022)||access(rt->exe,X_OK)||
       (rt->cwd=open(rt->root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC))<0||
       fstat(rt->cwd,&d)||(d.st_mode&0022)||(d.st_uid!=0&&d.st_uid!=geteuid())||
       (rt->cookies=openat(rt->cwd,"cookies",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC))<0||
       fstat(rt->cookies,&c)||c.st_uid!=geteuid()||(c.st_mode&0077))return false;
    if(cookies){
        struct stat s;
        if(*cookies!='/'||stat(cookies,&s)||s.st_dev!=c.st_dev||s.st_ino!=c.st_ino)return false;
    }
    if(asprintf(&rt->python,"PYTHONPATH=%s",rt->root)<0||asprintf(&rt->home,"HOME=%s",home)<0)return false;
    const char *display=getenv("DISPLAY"),*auth=getenv("XAUTHORITY");
    if((display&&asprintf(&rt->display,"DISPLAY=%s",display)<0)||
       (auth&&asprintf(&rt->xauthority,"XAUTHORITY=%s",auth)<0))return false;
    rt->lock=openat(rt->cookies,".videoroll-native-check.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    return rt->lock>=0&&!fstat(rt->lock,&l)&&S_ISREG(l.st_mode)&&l.st_uid==geteuid()&&
        l.st_nlink==1&&!(l.st_mode&0077)&&!flock(rt->lock,LOCK_EX|LOCK_NB);
}

static void close_runtime(runtime *rt) {
    if(rt->lock>=0)close(rt->lock);
    if(rt->cookies>=0)close(rt->cookies);
    if(rt->cwd>=0)close(rt->cwd);
    free(rt->root);free(rt->exe);free(rt->python);free(rt->home);free(rt->display);free(rt->xauthority);
}

static bool valid_name(const char *s) {
    if(!s||!*s||strlen(s)>64)return false;
    for(size_t i=0;s[i];i++) {
        char c=s[i];
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
             (i&&(c=='.'||c=='_'||c=='-'))))return false;
    }
    return true;
}

/* Check the exact descriptor identity, not a symlink or an already stale file. */
static bool file_current(int dir,const char *leaf,const struct stat *expected) {
    struct stat s;
    return !fstatat(dir,leaf,&s,AT_SYMLINK_NOFOLLOW)&&S_ISREG(s.st_mode)&&s.st_dev==expected->st_dev&&
        s.st_ino==expected->st_ino&&s.st_uid==geteuid()&&s.st_nlink==1&&!(s.st_mode&0077);
}

static bool write_all(int fd,const char *s,size_t n) {
    while(n){ssize_t k=write(fd,s,n);if(k<0&&errno==EINTR)continue;if(k<=0)return false;s+=k;n-=(size_t)k;}
    return !fsync(fd);
}

static bool refreshed(int fd,char **output,size_t *len) {
    struct stat s;
    if(fstat(fd,&s)||s.st_size<=0||s.st_size>(off_t)STATE_MAX)return false;
    size_t n=(size_t)s.st_size,off=0;
    unsigned char *data=malloc(n);
    if(!data)return false;
    while(off<n){ssize_t k=pread(fd,data+off,n-off,(off_t)off);if(k<0&&errno==EINTR)continue;if(k<=0)break;off+=(size_t)k;}
    bool ok=off==n&&vr_sau_native_import_secret(data,n,output,len,NULL)==VR_SAU_CANONICAL_OK;
    vr_crypto_clear(data,n);free(data);return ok;
}

static int64_t millis(void) {
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC,&t)?-1:(int64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}

enum child_result {CHILD_ERROR,CHILD_TIMEOUT,CHILD_INVALID,CHILD_VALID,CHILD_UNCLEAN};

static enum child_result run_browser(const runtime *rt,const char *platform,const char *name) {
    char *args[]={rt->exe,(char *)platform,"check","--account",(char *)name,NULL};
    char *env[]={rt->home,"PATH=/usr/local/bin:/usr/bin:/bin","LANG=C.UTF-8",rt->python,
        "SAU_HEADLESS=true","PYTHONDONTWRITEBYTECODE=1",NULL,NULL,NULL};
    size_t i=6;
    if(rt->display)env[i++]=rt->display;
    if(rt->xauthority)env[i]=rt->xauthority;
    int fd=open("/dev/null",O_RDWR|O_CLOEXEC);if(fd<0)return CHILD_ERROR;
    pid_t parent=getpid(),pid=fork();
    if(pid==0){
        umask(0077);
        if(setpgid(0,0)||prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent||fchdir(rt->cwd)||
           dup2(fd,0)<0||dup2(fd,1)<0||dup2(fd,2)<0)_exit(126);
        execve(rt->exe,args,env);
        _exit(127);
    }
    close(fd);
    if(pid<0)return CHILD_ERROR;
    (void)setpgid(pid,pid);
    int64_t start=millis();
    enum child_result result=CHILD_ERROR;
    while(!stopping&&start>=0){
        siginfo_t info={0};
        if(waitid(P_PID,(id_t)pid,&info,WEXITED|WNOHANG|WNOWAIT)){
            if(errno==EINTR)continue;
            break;
        }
        if(info.si_pid){
            if(info.si_code==CLD_EXITED&&info.si_status!=126&&info.si_status!=127)
                result=info.si_status?CHILD_INVALID:CHILD_VALID;
            break;
        }
        int64_t now=millis();
        if(now<0||now-start>=(int64_t)rt->seconds*1000){result=CHILD_TIMEOUT;break;}
        (void)nanosleep(&(struct timespec){.tv_nsec=20000000},NULL);
    }
    /* The unreaped leader reserves the process-group ID. Reap all adopted
     * descendants too; if one escaped the group, retain the cookie and exit
     * so the service supervisor can kill the entire cgroup. */
    (void)kill(-pid,SIGKILL);(void)kill(pid,SIGKILL);
    start=millis();
    for(;;){
        pid_t child=waitpid(-1,NULL,WNOHANG);
        if(child<0&&errno==ECHILD)return result;
        if(child<0&&errno!=EINTR)return CHILD_UNCLEAN;
        int64_t now=millis();
        if(now<0||start<0||now-start>=2000)return CHILD_UNCLEAN;
        if(!child)(void)nanosleep(&(struct timespec){.tv_nsec=20000000},NULL);
    }
}

static bool recover(vr_db_pool *db,vr_error *e) {
    vr_db_result *page=NULL,*r=NULL;
    vr_db_transaction *tx=NULL;
    char ids[32][2][37];size_t count=0;
    bool ok=vr_db_query_params(db,"SELECT id," ACCOUNT_ID " FROM operation_inbox WHERE " ENGINE
        " AND status='processing' AND lease_until<=now() AND " ACCOUNT_ID " ~ " UUID_RE
        " ORDER BY lease_until,id LIMIT 32",0,NULL,&page,e);
    if(ok){
        count=vr_db_result_rows(page);ok=count<=32U;
        for(size_t i=0;ok&&i<count;++i)for(size_t j=0;ok&&j<2U;++j){
            const char *id=vr_db_result_value(page,i,j,NULL);
            ok=id&&strlen(id)==36U;
            if(ok)memcpy(ids[i][j],id,37U);
        }
    }
    /* Pool results retain their connection until freed. This worker has one
     * connection: release the bounded page before beginning any transaction. */
    vr_db_result_free(page);page=NULL;
    for(size_t i=0;ok&&i<count&&!stopping;i++){
        const char *p[]={ids[i][0],ids[i][1]};
        ok=begin(db,&tx,&r,e)&&query(tx,"SELECT id FROM accounts WHERE id=$1::uuid FOR UPDATE",1,p+1,&r,e)&&
            query(tx,"WITH expired AS (UPDATE operation_inbox SET status='completed',result_json='{\"status\":\"error\"}'::jsonb,"
                " last_error='" INTERRUPTED "',completed_at=now(),updated_at=now(),"
                " lease_owner=NULL,lease_until=NULL WHERE id=$1::uuid AND " ENGINE " AND status='processing'"
                " AND lease_until<=now() AND " ACCOUNT_ID "=$2 RETURNING id)"
                " UPDATE accounts SET check_state='error',last_checked_at=now(),last_check_message='" INTERRUPTED "'"
                " WHERE id=$2::uuid AND check_state='checking' AND EXISTS(SELECT FROM expired)",2,p,&r,e)&&commit(&tx,e);
        if(tx){vr_db_transaction_rollback(tx);tx=NULL;}
    }
    vr_db_result_free(r);vr_db_result_free(page);return ok;
}

static bool tick(vr_db_pool *db,const runtime *rt,bool *worked,vr_error *e) {
    vr_db_result *candidate=NULL,*account=NULL,*lease=NULL,*r=NULL;
    vr_db_transaction *tx=NULL;
    char *decoded=NULL,*material=NULL,*replacement=NULL;
    size_t decoded_n=0,material_n=0,replacement_n=0;
    int file=-1;
    bool ok=false,keep=false;
    char leaf[100]={0};struct stat identity={0};
    *worked=false;
    if(!recover(db,e)||!vr_db_query_params(db,"SELECT id," ACCOUNT_ID " FROM operation_inbox WHERE " ENGINE
        " AND status='pending' AND " ACCOUNT_ID " ~ " UUID_RE " ORDER BY created_at,id LIMIT 1",0,NULL,&candidate,e))goto done;
    if(!vr_db_result_rows(candidate)||stopping){ok=true;goto done;}
    char operation_id[37],account_id[37];
    const char *op=col(candidate,0),*id=col(candidate,1);
    if(!op||!id||strlen(op)!=36U||strlen(id)!=36U)goto done;
    memcpy(operation_id,op,37U);memcpy(account_id,id,37U);
    vr_db_result_free(candidate);candidate=NULL;
    op=operation_id;id=account_id;
    if(!begin(db,&tx,&r,e)||!query(tx,"SELECT platform::text,name,is_active,check_state,"
        " CASE WHEN octet_length(secrets_encrypted)<=2097163 THEN secrets_encrypted END"
        " FROM accounts WHERE id=$1::uuid FOR UPDATE",1,&id,&account,e)||
        !query(tx,"SELECT id FROM operation_inbox WHERE id=$1::uuid AND " ENGINE " AND status='pending'"
            " AND " ACCOUNT_ID "=$2 FOR UPDATE",2,(const char *const[]){op,id},&r,e))goto done;
    if(!vr_db_result_rows(r)||stopping){ok=true;goto done;}
    const char *platform=col(account,0),*name=col(account,1),*secret=col(account,4);
    bool eligible=same(col(account,2),"t")&&same(col(account,3),"queued")&&
        (same(platform,"douyin")||same(platform,"kuaishou")||same(platform,"xiaohongshu"));
    if(!eligible){
        ok=query(tx,"UPDATE operation_inbox SET status='completed',result_json='{\"status\":\"skipped\"}',"
            " completed_at=now(),updated_at=now() WHERE id=$1::uuid",1,&op,&r,e)&&commit(&tx,e);
        *worked=ok;goto done;
    }
    if(!query(tx,"SELECT NOT EXISTS(SELECT FROM operation_inbox WHERE runtime_engine='rust-sau-login'"
        " AND status IN ('pending','processing') AND request_json->>'platform'=$2 AND request_json->>'account_name'=$3)"
        " AND NOT EXISTS(SELECT FROM publish_jobs WHERE account_id=$1::uuid AND state::text='submitting')",
        3,(const char *const[]){id,platform,name},&r,e))goto done;
    if(!same(col(r,0),"t")){ok=true;goto done;}
    char timeout[16];(void)snprintf(timeout,sizeof timeout,"%u",rt->seconds+60);
    if(!query(tx,"UPDATE accounts SET check_state='checking',last_check_message=NULL WHERE id=$1::uuid RETURNING xmin::text",1,&id,&r,e))goto done;
    char version[16];const char *xmin=col(r,0);
    if(!xmin||strlen(xmin)>=sizeof version)goto done;
    strcpy(version,xmin);
    if(!query(tx,"UPDATE operation_inbox SET status='processing',attempt_count=attempt_count+1,lease_owner='c-sau-check',"
        " lease_until=now()+($2::integer*interval '1 second'),heartbeat_at=now(),updated_at=now() WHERE id=$1::uuid"
        " RETURNING attempt_count,lease_until",2,(const char *const[]){op,timeout},&lease,e)||!commit(&tx,e))goto done;
    *worked=true;
    const char *state="error",*message="SAU state unavailable; check credentials or stale cookie file";
    if(!stopping&&valid_name(name)&&secret&&
       vr_secret_compat_decode(secret,strlen(secret),&decoded,&decoded_n,e)&&decoded&&
       vr_sau_native_import_secret((const unsigned char *)decoded,decoded_n,&material,&material_n,NULL)==VR_SAU_CANONICAL_OK){
        (void)snprintf(leaf,sizeof leaf,"%s_%s.json",platform,name);
        file=openat(rt->cookies,leaf,O_CREAT|O_EXCL|O_RDWR|O_NOFOLLOW|O_CLOEXEC,0600);
        if(file>=0&&!fstat(file,&identity)&&file_current(rt->cookies,leaf,&identity)&&
           write_all(file,material+PREFIX,material_n-PREFIX)){
            enum child_result cr=run_browser(rt,platform,name);
            if(cr==CHILD_UNCLEAN){keep=true;goto done;}
            if(cr==CHILD_VALID){
                if(file_current(rt->cookies,leaf,&identity)&&refreshed(file,&replacement,&replacement_n)){
                    state="valid";message="cookie valid";
                }else message="SAU returned invalid storage_state";
            }else if(cr==CHILD_TIMEOUT||cr==CHILD_INVALID){
                state="invalid";message=cr==CHILD_TIMEOUT?"SAU check timed out":"SAU check failed";
            }else message=stopping?INTERRUPTED:"SAU check process failed";
        }
    }
    if(file>=0){
        if(!file_current(rt->cookies,leaf,&identity)||unlinkat(rt->cookies,leaf,0)){
            state="error";message="SAU cookie cleanup not verified; inspect runtime before retry";
        }
        close(file);file=-1;
    }
    ok=begin(db,&tx,&r,e)&&query(tx,"SELECT id FROM accounts WHERE id=$1::uuid FOR UPDATE",1,&id,&r,e)&&
        query(tx,"WITH finished AS (UPDATE operation_inbox SET status='completed',result_json=jsonb_build_object('status',$5::text),"
        " completed_at=now(),updated_at=now(),lease_owner=NULL,lease_until=NULL WHERE id=$1::uuid AND " ENGINE
        " AND status='processing' AND lease_owner='c-sau-check' AND " ACCOUNT_ID "=$2 AND attempt_count=$3::integer"
        " AND lease_until=$4::timestamptz AND lease_until>now() RETURNING id) UPDATE accounts SET check_state=$5,"
        " last_checked_at=now(),last_check_message=$6,secrets_encrypted=coalesce($7,secrets_encrypted)"
        " WHERE id=$2::uuid AND is_active AND check_state='checking' AND xmin=$8::xid AND EXISTS(SELECT FROM finished)",
        8,(const char *const[]){op,id,col(lease,0),col(lease,1),state,message,same(state,"valid")?replacement:NULL,version},&r,e)&&commit(&tx,e);
done:
    if(file>=0){if(!keep&&file_current(rt->cookies,leaf,&identity))(void)unlinkat(rt->cookies,leaf,0);close(file);}
    vr_secret_compat_free(decoded,decoded_n);vr_secret_compat_free(material,material_n);vr_secret_compat_free(replacement,replacement_n);
    if(tx)vr_db_transaction_rollback(tx);
    vr_db_result_free(r);vr_db_result_free(candidate);vr_db_result_free(account);vr_db_result_free(lease);
    return ok;
}

int vr_sau_check_worker_main(bool resident) {
    /* Existing deployments keep their resident role name. Enabling native
     * login/publish switches it to the one shared, exclusively owned actor. */
    if(flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_LOGIN")||flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_PUBLISH"))
        return vr_sau_native_worker_main(resident);
    runtime rt={.cwd=-1,.cookies=-1,.lock=-1};
    vr_config cfg;vr_error e={0};vr_db_pool *db=NULL;
    int status=2;
    struct sigaction sa={.sa_handler=stop};sigemptyset(&sa.sa_mask);
    if(!flag("VIDEOROLL_V2_SAU_ENABLE_NATIVE_CHECK")||flag("VIDEOROLL_C_SAU_EXTERNAL_CHECKER")||
       !vr_config_load_sau_readonly(&cfg,&e)||!open_runtime(&rt)||prctl(PR_SET_CHILD_SUBREAPER,1)||
       sigaction(SIGINT,&sa,NULL)||sigaction(SIGTERM,&sa,NULL)){
        (void)fputs("SAU check worker requires native-only mode, a trusted executable/runtime, private cookie directory and exclusive lock\n",stderr);
        goto done;
    }
    status=1;
    if(!vr_db_pool_open(cfg.database_url,1U,10U,&db,&e))goto failed;
    do{
        bool worked=false;
        if(!tick(db,&rt,&worked,&e))goto failed;
        if(resident&&!worked&&!stopping)(void)nanosleep(&(struct timespec){.tv_sec=1},NULL);
    }while(resident&&!stopping);
    status=0;goto done;
failed:
    (void)fputs("SAU check tick failed; inspect runtime and leases before retry\n",stderr);
done:
    if(db)vr_db_pool_close(db);
    vr_crypto_clear(&e,sizeof(e));close_runtime(&rt);return status;
}
