#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_settings.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static void sql(vr_db_pool *db,const char *q){
    vr_error e={0};vr_db_result *r=NULL;
    assert(vr_db_query_params(db,q,0,NULL,&r,&e));vr_db_result_free(r);
}
static int64_t clock_ms(void *arg){(void)arg;return vr_resource_local_monotonic_ms();}
typedef struct {atomic_uint calls;} sample_ctx;
static bool synthetic_local(void *arg,const char *key,int64_t deadline,const atomic_bool *cancelled,char **body){
    (void)deadline;(void)cancelled;sample_ctx *c=arg;unsigned n=atomic_fetch_add(&c->calls,1U)+1U;
    *body=malloc(64U);if(!*body)return false;
    snprintf(*body,64U,"{\"synthetic\":%u,\"enabled\":%s}",n,key?"true":"false");return true;
}
static vr_resource_json_snapshot *get(vr_resource_cache *c,vr_db_pool *db){
    vr_resource_cache_state state;vr_error e={0};
    vr_resource_cache_job *job=vr_resource_local_sampler_submit_db(c,db,NULL,0U,1000U,NULL,&state,&e);
    assert(job);vr_resource_json_snapshot *out=NULL;
    for(unsigned i=0;i<2000U;++i){
        state=vr_resource_cache_poll_json(job,clock_ms(NULL),&out);
        if(state!=VR_RESOURCE_PENDING){assert(state==VR_RESOURCE_OK&&out);vr_resource_cache_job_free(job);return out;}
        struct timespec t={.tv_nsec=1000000L};(void)nanosleep(&t,NULL);
    }
    assert(!"cache timeout");return NULL;
}
static void set(vr_db_pool *db,const char *value){
    vr_error e={0};vr_db_result *r=NULL;const char *p[]={value};
    assert(vr_db_query_params(db,"INSERT INTO app_settings(key,value_json,version) VALUES('subtitle.auto_profile',$1::jsonb,7)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json",1,p,&r,&e));
    vr_db_result_free(r);
}
static void session_settings(vr_db_pool *db,char result[96]){
    vr_db_result *r=NULL;vr_error e={0};
    assert(vr_db_query_params(db,"SELECT current_setting('statement_timeout')||'/'||current_setting('lock_timeout')||'/'||current_setting('transaction_read_only')",0,NULL,&r,&e));
    size_t n=0;const char *v=vr_db_result_value(r,0,0,&n);assert(v&&n<96U);
    memcpy(result,v,n);result[n]=0;vr_db_result_free(r);
}
static bool hex32(const char *s){
    return s&&strlen(s)==32U&&strspn(s,"0123456789abcdef")==32U;
}
extern char **environ;
static bool disposable_dsn(const char *url){
    /* libpq PGHOSTADDR/PGSERVICE/other PG* can override connection
     * behavior despite a fixed DSN. Reject all of them before connect. */
    for(char **e=environ;e&&*e;++e)if(!strncmp(*e,"PG",2U))return false;
    const char *expected=getenv("VR_RESOURCE_SETTINGS_TEST_DSN"),*ns=getenv("VR_RESOURCE_SETTINGS_TEST_NETNS");
    const char *marker=getenv("VR_RESOURCE_SETTINGS_TEST_MARKER");
    if(!expected||strcmp(expected,url)||!ns||!hex32(marker))return false;
    char current[128];ssize_t seen=readlink("/proc/self/ns/net",current,sizeof(current)-1U);
    if(seen<=0)return false;
    current[seen]=0;if(strcmp(current,ns))return false;
    const char *prefix="postgresql://postgres:";
    if(strncmp(url,prefix,strlen(prefix)))return false;
    const char *p=url+strlen(prefix);
    if(strlen(p)<32U||strspn(p,"0123456789abcdef")!=32U)return false;
    p+=32U;const char *host="@127.0.0.1:";
    if(strncmp(p,host,strlen(host)))return false;
    p+=strlen(host);
    unsigned port=0,digits=0;
    while(*p>='0'&&*p<='9'&&digits<5U){port=port*10U+(unsigned)(*p-'0');++digits;++p;}
    return digits&&port&&port<=65535U&&!strcmp(p,"/postgres");
}
int main(int argc,char **argv){
    if(argc!=3||!disposable_dsn(argv[1]))return 2;
    vr_db_pool *db=NULL;vr_error e={0};
    assert(vr_db_pool_open(argv[1],2U,1U,&db,&e));
    /* Fixed private fixture marker required before any test writes. */
    vr_db_result *r=NULL;assert(vr_db_query_params(db,"SELECT marker FROM vr_resource_settings_fixture",0,NULL,&r,&e));
    size_t n=0;const char *m=vr_db_result_value(r,0,0,&n);
    assert(m&&n==32U&&!memcmp(m,getenv("VR_RESOURCE_SETTINGS_TEST_MARKER"),32U));vr_db_result_free(r);
    if(!strcmp(argv[2],"read")){
        char *profile=NULL;
        if(vr_resource_settings_profile(db,clock_ms(NULL)+2000,NULL,&profile,&e)){
            assert(profile);printf("OK %s\n",profile);free(profile);
        }else {assert(!profile);puts("HOLD");}
    }else{
        assert(!strcmp(argv[2],"cache"));sample_ctx sc;atomic_init(&sc.calls,0U);
        vr_resource_cache *cache=vr_resource_cache_create_json(4U,clock_ms,synthetic_local,&sc);assert(cache);
        set(db,"{}");vr_resource_json_snapshot *a=get(cache,db),*b=get(cache,db);
        assert(a==b&&atomic_load(&sc.calls)==1U);vr_resource_json_snapshot_release(b);
        set(db,"{\"use_intel_gpu\":true}");b=get(cache,db);assert(a!=b&&atomic_load(&sc.calls)==2U);
        set(db,"{\"use_intel_gpu\":true,\"ignored\":1e309}");
        vr_resource_cache_state status;
        assert(!vr_resource_local_sampler_submit_db(cache,db,NULL,0U,1000U,NULL,&status,&e)&&status==VR_RESOURCE_FAILED);
        assert(atomic_load(&sc.calls)==2U);
        set(db,"{\"use_intel_gpu\":true,\"private\":\"synthetic-secret-not-returned\"}");
        vr_resource_json_snapshot *c=get(cache,db);assert(b==c);vr_resource_json_snapshot_release(c);
        vr_db_transaction *lock=NULL;assert(vr_db_transaction_begin(db,&lock,&e));
        assert(vr_db_transaction_query(lock,"LOCK TABLE app_settings IN ACCESS EXCLUSIVE MODE",0,NULL,&r,&e));vr_db_result_free(r);
        char before[96],after[96];session_settings(db,before); /* second connection */
        int64_t start=clock_ms(NULL);
        assert(!vr_resource_local_sampler_submit_db(cache,db,NULL,0U,150U,NULL,&status,&e));
        assert(clock_ms(NULL)-start<2000&&atomic_load(&sc.calls)==2U);
        session_settings(db,after);assert(!strcmp(before,after)); /* rollback restored local settings */
        vr_db_transaction_rollback(lock);
        atomic_bool cancelled=ATOMIC_VAR_INIT(true);
        assert(!vr_resource_local_sampler_submit_db(cache,db,NULL,0U,1000U,&cancelled,&status,&e)&&status==VR_RESOURCE_CANCELLED);
        c=get(cache,db);assert(c==b);vr_resource_json_snapshot_release(c);
        /* Reused connection should not retain local timeout or read-only setting. */
        sql(db,"SET application_name='vr-resource-settings-fixture'");
        vr_resource_cache_stop(cache);assert(vr_resource_cache_wait_stopped(cache,3000U));assert(vr_resource_cache_destroy(cache));
        vr_resource_json_snapshot_release(a);vr_resource_json_snapshot_release(b);
        puts("PASS actual DB profile-before-fresh-cache, key refresh, invalid ignored number hold, lock timeout rollback, cancellation");
    }
    vr_db_pool_close(db);return 0;
}
