#define _POSIX_C_SOURCE 200809L
#include "videoroll/system_resource_settings.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* The jsonb text decoder in original sqlx/serde_json must accept the whole
 * Value, including ignored properties. SQL guards the complete value:
 * byte cap, <=32768 nodes, <=127 nested containers, finite conservative
 * decimal subset (canonical jsonb numeric text <=128 chars, no exponent).
 * All numbers in this subset are representable by serde_json's finite f64
 * or native integer path; larger/ambiguous numbers intentionally held.
 * JSONB UTF-8/text syntax is already validated by PostgreSQL. Return only
 * validity and bool, never a string/key/value from the original document.
 */
static const char profile_sql[]=
    "WITH RECURSIVE selected AS MATERIALIZED (SELECT value_json AS v FROM app_settings WHERE key=$1),"
    " bounded AS MATERIALIZED (SELECT v FROM selected WHERE octet_length(v::text)<=1048576),"
    " walk(v,d) AS (SELECT v,1 FROM bounded UNION ALL SELECT t.child,w.d+1 FROM walk w"
    " CROSS JOIN LATERAL (SELECT a AS child FROM jsonb_array_elements(CASE WHEN jsonb_typeof(w.v)='array' THEN w.v ELSE '[]'::jsonb END) a"
    " UNION ALL SELECT e.value FROM jsonb_each(CASE WHEN jsonb_typeof(w.v)='object' THEN w.v ELSE '{}'::jsonb END) e) t"
    " WHERE w.d<128),"
    " checked AS MATERIALIZED (SELECT count(*)<=32768 AND COALESCE(bool_and("
    " CASE jsonb_typeof(v) WHEN 'number' THEN length(v::text)<=128 AND v::text~'^-?[0-9]+([.][0-9]+)?$'"
    " WHEN 'array' THEN d<128 WHEN 'object' THEN d<128 ELSE true END),true) AS valid"
    " FROM (SELECT v,d FROM walk LIMIT 32769) nodes),"
    " admitted AS (SELECT current_setting('server_encoding')='UTF8' AND current_setting('client_encoding')='UTF8' AND (NOT EXISTS(SELECT 1 FROM selected) OR"
    " (EXISTS(SELECT 1 FROM bounded) AND (SELECT valid FROM checked))) AS valid)"
    " SELECT valid::text,CASE WHEN valid THEN COALESCE((SELECT v->'use_intel_gpu'='true'::jsonb FROM bounded),false)::text"
    " ELSE 'false' END FROM admitted";
static bool gate(int64_t deadline,const atomic_bool *cancelled,vr_error *error){
    int64_t now=vr_resource_local_monotonic_ms();
    if((cancelled&&atomic_load(cancelled))||now<0||now>=deadline){
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"resource settings deadline or cancellation");return false;
    }
    return true;
}
static bool cmd(vr_db_transaction *tx,const char *sql,int n,const char *const values[],vr_error *error){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,n,values,&r,error);
    vr_db_result_free(r);return ok;
}
static bool exact(const vr_db_result *r,size_t col,const char *s){
    size_t n=0;const char *v=vr_db_result_value(r,0,col,&n);return v&&n==strlen(s)&&!memcmp(v,s,n);
}
bool vr_resource_settings_profile(vr_db_pool *db,int64_t deadline,const atomic_bool *cancelled,
    char **profile,vr_error *error){
    if(!profile)return false;
    *profile=NULL;int64_t now=vr_resource_local_monotonic_ms();
    if(!db||now<0||deadline<=0||(deadline>now&&deadline-now>10000LL)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid resource settings deadline");return false;
    }
    if(!gate(deadline,cancelled,error))return false;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;bool ok=false,enabled=false;
    if(!vr_db_transaction_begin(db,&tx,error))return false;
    if(!gate(deadline,cancelled,error)||!cmd(tx,"SET TRANSACTION READ ONLY",0,NULL,error)||
       !gate(deadline,cancelled,error))goto done;
    now=vr_resource_local_monotonic_ms();
    if(now<0||now>=deadline)goto done;
    char timeout[32];int n=snprintf(timeout,sizeof(timeout),"%" PRId64 "ms",deadline-now);
    if(n<=0||(size_t)n>=sizeof(timeout))goto done;
    const char *limits[]={timeout};
    if(!cmd(tx,"SELECT set_config('statement_timeout',$1,true),set_config('lock_timeout',$1,true)",1,limits,error)||
       !gate(deadline,cancelled,error))goto done;
    const char *values[]={"subtitle.auto_profile"};
    if(!vr_db_transaction_query(tx,profile_sql,1,values,&r,error)||!gate(deadline,cancelled,error))goto done;
    if(vr_db_result_type(r)!=VR_DB_RESULT_ROWS||vr_db_result_rows(r)!=1U||vr_db_result_columns(r)!=2U||
       !exact(r,0,"true")||(!exact(r,1,"true")&&!exact(r,1,"false"))){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"resource settings value not qualified");goto done;
    }
    enabled=exact(r,1,"true");ok=true;
done:
    vr_db_result_free(r);
    if(!ok){
        vr_db_transaction_rollback(tx);
        if(error&&error->code==VR_ERROR_NONE)vr_error_set(error,VR_ERROR_UNAVAILABLE,"resource settings query incomplete");
        return false;
    }
    if(!vr_db_transaction_commit(tx,error)||!gate(deadline,cancelled,error))return false;
    *profile=strdup(enabled?"{\"use_intel_gpu\":true}":"{}");
    if(!*profile){vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"resource profile allocation failed");return false;}
    return true;
}
typedef struct {vr_db_pool *db;int64_t deadline;const atomic_bool *cancelled;vr_error *error;} read_context;
static bool read_profile(void *arg,char **profile){
    read_context *c=arg;return vr_resource_settings_profile(c->db,c->deadline,c->cancelled,profile,c->error);
}
vr_resource_cache_job *vr_resource_local_sampler_submit_db(vr_resource_cache *cache,vr_db_pool *db,
    const unsigned char *env,size_t env_n,uint32_t timeout,const atomic_bool *cancelled,
    vr_resource_cache_state *immediate,vr_error *error){
    if(immediate)*immediate=VR_RESOURCE_FAILED;
    vr_error_clear(error);
    int64_t now=vr_resource_local_monotonic_ms();
    if(!db||!timeout||timeout>10000U||now<0||now>INT64_MAX-(int64_t)timeout)return NULL;
    read_context c={db,now+(int64_t)timeout,cancelled,error};
    vr_resource_cache_job *job=vr_resource_local_sampler_submit(cache,read_profile,&c,env,env_n,timeout,immediate);
    if(job&&((cancelled&&atomic_load(cancelled))||vr_resource_local_monotonic_ms()>=c.deadline)){
        vr_resource_cache_job_free(job);job=NULL;
    }
    if(!job&&immediate){
        if(cancelled&&atomic_load(cancelled))*immediate=VR_RESOURCE_CANCELLED;
        else if(vr_resource_local_monotonic_ms()>=c.deadline)*immediate=VR_RESOURCE_TIMEOUT;
    }
    return job;
}
