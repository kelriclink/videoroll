#define _GNU_SOURCE
#include "youtube_subscription_startup.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define UUID "279f5128-211d-4bc7-9e29-50bbe63b2c31"
#define ROW " WHERE id='" UUID "'"
#define CHANNEL "UC0123456789012345678901"
#define URL "https://www.youtube.com/"
#define COOKIE "{\"cookies_txt_enc\":\"fixture-marker\",\"cookies_enabled\":false}"
#define VIDEO "{\"id\":\"Abc0123_xyz\"}\n"

/* The only executable is this same test binary. No network, shell, actual
 * downloader, path substitution, process wrappers replacing real I/O or
 * external data. Distinct canonical fixture IDs select child behavior. */
static int child(int argc,char **argv){
    assert(!getenv("VR_FLAT_FIXTURE_DB")&&!getenv("YOUTUBE_USER_AGENT"));
    assert(!strcmp(getenv("HOME"),"/nonexistent")&&getpgrp()==getpid());
    assert(fcntl(77,F_GETFD)<0&&errno==EBADF);
    char byte;assert(read(STDIN_FILENO,&byte,1)==0);
    const char *fixed[]={"/proc/self/exe","--ignore-config","--flat-playlist","--dump-json",
        "--no-warnings","--no-playlist-reverse","--no-plugin-dirs","--no-cache-dir",
        "--retries","3","--fragment-retries","3","--user-agent","flat-fixture","--socket-timeout","20"};
    assert(argc==18||argc==20);
    for(size_t i=0;i<sizeof(fixed)/sizeof(*fixed);++i)assert(!strcmp(argv[i],fixed[i]));
    assert(!strcmp(argv[argc-2],"--"));
    const char *url=argv[argc-1];
    if(argc==20){
        assert(!strcmp(argv[16],"--extractor-args")&&!strcmp(argv[17],"youtube:player_client=default,web_embedded"));
        if(!strcmp(url,URL "channel/" CHANNEL "/videos"))fputs(VIDEO VIDEO,stdout);
        else {
            assert(!strcmp(url,URL "channel/" CHANNEL "/shorts"));
            fputs(VIDEO "{\"id\":\"12345678901\"}\n",stdout);
        }
        return 0;
    }
    assert(!strncmp(url,URL "playlist?list=",strlen(URL "playlist?list=")));
    const char *mode=url+strlen(URL "playlist?list=");
    if(!strcmp(mode,"PLexit001")){fputs(VIDEO,stdout);return 7;}
    if(!strcmp(mode,"PLempty01"))return 0;
    if(!strcmp(mode,"PLhuge001")){
        char bytes[8192]={0};
        for(unsigned i=0;i<2561;i++)assert(fwrite(bytes,1,sizeof(bytes),stdout)==sizeof(bytes));
        return 0;
    }
    if(!strcmp(mode,"PLsignal1")){raise(SIGTERM);return 1;}
    if(!strcmp(mode,"PLlive001")){
        pid_t p=fork();assert(p>=0);
        if(p>0)return 0; /* leader exits; descendant owns stdout */
        alarm(10); /* bound even a failed process-group cleanup assertion */
        assert(write(STDOUT_FILENO,"!",1)==1);
        for(;;)pause();
    }
    assert(!strcmp(mode,"PLheart01"));
    assert(write(STDOUT_FILENO,"!",1)==1);
    fputs("\n" VIDEO,stdout);return 0;
}

static vr_db_pool *db;
static vr_subscription_worker *w;
static atomic_bool stop;
static vr_error e;
static pid_t leader;
static unsigned renews;
static time_t advance;
enum action {NORMAL,HEARTBEAT,CANCEL,LOST,COOKIES,PROXY,TIMEOUT};
static enum action action;

static void sql(const char *statement,const char *value,bool check){
    vr_db_result *r=NULL;
    assert(vr_db_query_params(db,statement,value?1:0,value?(const char *const[]){value}:NULL,&r,&e));
    if(check)assert(vr_db_result_rows(r)==1&&!strcmp(vr_db_result_value(r,0,0,NULL),"t"));
    vr_db_result_free(r);
}
static void settings(const char *v){
    sql("INSERT INTO app_settings(key,value_json) VALUES ('youtube.settings',$1::jsonb) "
        "ON CONFLICT (key) DO UPDATE SET value_json=excluded.value_json",v,false);
}
bool __real_vr_db_transaction_query(vr_db_transaction *,const char *,int,const char *const *,vr_db_result **,vr_error *);
bool __wrap_vr_db_transaction_query(vr_db_transaction *tx,const char *q,int n,const char *const *args,
                                    vr_db_result **r,vr_error *err){
    if(strstr(q,"UPDATE youtube_sources SET scan_lock_until="))++renews;
    return __real_vr_db_transaction_query(tx,q,n,args,r,err);
}
int __real_posix_spawn(pid_t *,const char *,const posix_spawn_file_actions_t *,const posix_spawnattr_t *,
                       char *const [],char *const []);
int __wrap_posix_spawn(pid_t *pid,const char *path,const posix_spawn_file_actions_t *a,const posix_spawnattr_t *attr,
                       char *const argv[],char *const env[]){
    assert(!leader&&renews&&!strcmp(path,"/proc/self/exe")&&!atomic_load(&stop));
    int rc=__real_posix_spawn(pid,path,a,attr,argv,env);
    if(!rc)leader=*pid;
    return rc;
}
int __real_clock_gettime(clockid_t,struct timespec *);
int __wrap_clock_gettime(clockid_t id,struct timespec *t){
    int rc=__real_clock_gettime(id,t);
    if(!rc&&id==CLOCK_MONOTONIC)t->tv_sec+=advance;
    return rc;
}
ssize_t __real_read(int,void *,size_t);
ssize_t __wrap_read(int fd,void *buf,size_t n){
    ssize_t count=__real_read(fd,buf,n);
    if(leader&&count>0&&*(char *)buf=='!'){
        advance=action==TIMEOUT?241:action==HEARTBEAT?21:2;
        if(action==CANCEL)atomic_store(&stop,true);
        if(action==LOST)sql("UPDATE youtube_sources SET scan_lock_owner='other'" ROW,NULL,false);
        if(action==COOKIES)settings(COOKIE);
        if(action==PROXY)settings("{\"proxy\":\"http://fixture.invalid\"}");
    }
    return count;
}

static void seed(const char *id){
    sql("DELETE FROM youtube_sources" ROW,NULL,false);
    sql("INSERT INTO youtube_sources(id,source_type,source_id,source_url,auto_process) VALUES "
        "('" UUID "',CASE WHEN $1='" CHANNEL "' THEN 'channel' ELSE 'playlist' END::youtube_source_type,"
        "$1,'https://m.youtube.com/ignored',false)",id,false);
}
static vr_youtube_subscription_due *claim(const char *id){
    seed(id);
    settings(!strcmp(id,CHANNEL)?"{\"compatibility_mode_enabled\":true}":"{}");
    vr_youtube_subscription_due *d=NULL;
    assert(vr_subscription_worker_claim_direct_flat(w,UUID,60,&d,&e)==VR_SUB_SCOPE_READY&&d);
    assert(!vr_subscription_worker_flat_attempt(w,d,VR_SUB_PRIMARY,true,NULL,0,&e));
    renews=0;return d;
}
static void run(vr_youtube_subscription_due *d,enum action a,vr_source_provider_outcome expected){
    action=a;advance=0;leader=0;
    vr_source_provider_outcome result=vr_subscription_worker_execute_direct_flat(w,d,&e);
    if(result!=expected)fprintf(stderr,"action %d: got %d expected %d (%s)\n",a,result,expected,e.message);
    assert(result==expected&&leader>0);
    int status;assert(waitpid(leader,&status,WNOHANG)==-1&&errno==ECHILD);
    if(a>=CANCEL){
        assert(advance&&waitpid(-leader,&status,0)>0&&WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL);
    }
    assert(kill(-leader,0)<0&&errno==ESRCH);
    leader=0;advance=0;atomic_store(&stop,false);
    if(result==VR_SOURCE_PROVIDER_HELD){
        assert(vr_subscription_worker_execute_direct_flat(w,d,&e)==VR_SOURCE_PROVIDER_HELD&&!leader);
        sql("SELECT last_scan_finished_at IS NULL AND total_scan_count=0 FROM youtube_sources" ROW,NULL,true);
    }
}
static void phase(vr_youtube_subscription_due *d,vr_youtube_subscription_phase expected){
    vr_youtube_subscription_intent view={0};assert(vr_subscription_worker_view(w,d,&view)&&view.phase==expected);
}

static void rejected(vr_subscription_worker *worker,vr_subscription_scope_result scope){
    vr_youtube_subscription_due *d=NULL;
    assert(vr_subscription_worker_claim_direct_flat(worker,UUID,60,&d,&e)==scope&&!d&&!leader);
    sql("SELECT last_scan_started_at IS NULL AND scan_lock_owner IS NULL FROM youtube_sources" ROW,NULL,true);
}
static void scope_checks(vr_config config){
    seed(CHANNEL);
    const char *bad[]={COOKIE,"{\"cookies_enabled\":true}","{\"parallel_download_connections\":17}",
        "{\"extractor_args\":{}}","{\"compatibility_mode_enabled\":1}","[]","null","17"};
    for(size_t i=0;i<sizeof(bad)/sizeof(*bad);i++){settings(bad[i]);rejected(w,VR_SUB_SCOPE_HELD);}
    settings("{\"proxy\":\"http://fixture.invalid\"}");rejected(w,VR_SUB_SCOPE_PROXY);settings("{}");
    const char *vars[]={"YOUTUBE_COOKIE_FILE","YOUTUBE_PROXY","HTTPS_PROXY","YOUTUBE_EXTRACTOR_ARGS_JSON",
        "YTDLP_SOCKET_TIMEOUT_SECONDS"};
    for(size_t i=0;i<sizeof(vars)/sizeof(*vars);i++){
        assert(!setenv(vars[i],"invalid",1));rejected(w,VR_SUB_SCOPE_HELD);assert(!unsetenv(vars[i]));
    }
    config.youtube_cookie_file="unused";
    vr_subscription_worker *other=vr_subscription_worker_create(db,&config,&stop,&e);
    assert(other);rejected(other,VR_SUB_SCOPE_HELD);vr_subscription_worker_destroy(other);
    vr_youtube_subscription_due *d=NULL;
    assert(vr_subscription_worker_claim_direct(w,UUID,60,&d,&e)==VR_SUB_SCOPE_READY);
    assert(vr_subscription_worker_execute_direct_flat(w,d,&e)==VR_SOURCE_PROVIDER_HELD&&!leader);
    vr_youtube_subscription_free(d);
    d=claim(CHANNEL);settings("{}");
    assert(vr_subscription_worker_execute_direct_flat(w,d,&e)==VR_SOURCE_PROVIDER_HELD&&!renews&&!leader);
    vr_youtube_subscription_free(d);
    d=claim(CHANNEL);atomic_store(&stop,true);
    assert(vr_subscription_worker_execute_direct_flat(w,d,&e)==VR_SOURCE_PROVIDER_HELD&&!renews&&!leader);
    atomic_store(&stop,false);vr_youtube_subscription_free(d);
}

int main(int argc,char **argv){
    if(argc>1)return child(argc,argv);
    assert(getenv("VR_FLAT_FIXTURE_DB")&&getenv("YOUTUBE_USER_AGENT"));
    assert(!prctl(PR_SET_CHILD_SUBREAPER,1,0,0,0)&&dup2(STDIN_FILENO,77)==77);
    assert(vr_db_pool_open(getenv("VR_FLAT_FIXTURE_DB"),1,2,&db,&e));
    sql("SELECT current_setting('server_version_num')::int BETWEEN 180000 AND 189999 AND inet_server_addr() IS NULL",NULL,true);
    vr_config config={.download_binary="/proc/self/exe",.source_scanner_enabled=true};
    w=vr_subscription_worker_create(db,&config,&stop,&e);assert(w);scope_checks(config);
    vr_youtube_subscription_due *d=claim(CHANNEL);
    run(d,NORMAL,VR_SOURCE_PROVIDER_OK);phase(d,VR_SUB_SHORTS);
    run(d,NORMAL,VR_SOURCE_PROVIDER_OK);phase(d,VR_SUB_FEED_READY);
    assert(renews==2&&vr_subscription_worker_execute_direct_flat(w,d,&e)==VR_SOURCE_PROVIDER_HELD&&!leader);
    char *json=NULL;size_t len=0;
    assert(vr_subscription_worker_finish(w,d,&json,&len,&e)==VR_SUB_FINISH_SUCCEEDED&&json&&len);
    free(json);json=NULL;vr_youtube_subscription_free(d);
    sql("SELECT last_scan_discovered_count=2 AND last_scan_created_count=2 FROM youtube_sources" ROW,NULL,true);
    const char *ids[]={"PLempty01","PLexit001","PLhuge001"};
    for(size_t i=0;i<3;i++){
        d=claim(ids[i]);run(d,NORMAL,i?VR_SOURCE_PROVIDER_FAILED:VR_SOURCE_PROVIDER_OK);phase(d,VR_SUB_RSS);
        vr_youtube_subscription_free(d);
    }
    d=claim("PLsignal1");run(d,NORMAL,VR_SOURCE_PROVIDER_HELD);vr_youtube_subscription_free(d);
    d=claim("PLheart01");run(d,HEARTBEAT,VR_SOURCE_PROVIDER_OK);assert(renews==2);
    settings(COOKIE);
    assert(vr_subscription_worker_finish(w,d,&json,&len,&e)==VR_SUB_FINISH_HELD&&!json);
    vr_youtube_subscription_free(d);
    for(enum action a=CANCEL;a<=TIMEOUT;a++){
        d=claim("PLlive001");run(d,a,a==TIMEOUT?VR_SOURCE_PROVIDER_FAILED:VR_SOURCE_PROVIDER_HELD);
        if(a==TIMEOUT)phase(d,VR_SUB_RSS);
        vr_youtube_subscription_free(d);
    }
    sql("SELECT count(*)=2 FROM tasks",NULL,true);
    vr_subscription_worker_destroy(w);vr_db_pool_close(db);close(77);
    puts("direct flat worker: PG18 settings, argv, feed, stop, lease, heartbeat, overflow and child cleanup passed");
    return 0;
}
