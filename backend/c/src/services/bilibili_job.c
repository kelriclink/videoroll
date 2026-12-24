#define _POSIX_C_SOURCE 200809L
#include "videoroll/bilibili_job.h"
#include <stdlib.h>
#include <string.h>

/* chrono's UTC serialization uses 0, 3 or 6 fractional digits at PG precision. */
#define TIMESTAMP(field) "to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
    "||CASE WHEN to_char(" field " AT TIME ZONE 'UTC','US')='000000' THEN ''" \
    " WHEN right(to_char(" field " AT TIME ZONE 'UTC','US'),3)='000'" \
    " THEN '.'||to_char(" field " AT TIME ZONE 'UTC','MS')" \
    " ELSE '.'||to_char(" field " AT TIME ZONE 'UTC','US') END||'Z'"

#define TS_SEVERITY(field) "CASE WHEN " field " IS NULL THEN 0" \
    " WHEN NOT isfinite(" field ") THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC')>262142 THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 1 ELSE 0 END"

/* Original publish_job selects only its seven public fields by UUID (not
 * platform), requiring both Chrono timestamps. Keep qualification and
 * projection in one bounded, read-only snapshot on a deferred worker. */
unsigned int vr_bilibili_job_read(vr_db_pool *db,const char *job_id,const atomic_bool *cancel,char **response){
    static const char sql[]=
        "WITH selected AS MATERIALIZED (SELECT id,task_id,state,aid,bvid,created_at,updated_at,"
        "GREATEST(CASE WHEN task_id IS NULL OR state IS NULL OR created_at IS NULL OR updated_at IS NULL THEN 2 ELSE 0 END,"
        TS_SEVERITY("created_at") "," TS_SEVERITY("updated_at") ") AS severity FROM publish_jobs WHERE id=$1::uuid),"
        "projected AS (SELECT severity,CASE WHEN severity=0 THEN jsonb_build_object('id',id,'task_id',task_id,'state',state::text,"
        "'aid',aid,'bvid',bvid,'created_at'," TIMESTAMP("created_at") ",'updated_at'," TIMESTAMP("updated_at") ")::text END AS body FROM selected)"
        " SELECT severity::text,CASE WHEN octet_length(body)<=2097152 THEN body END FROM projected";
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error error;unsigned int status=500U;
    *response=NULL;
    if((cancel&&atomic_load(cancel))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancel&&atomic_load(cancel))||!vr_db_transaction_query(tx,sql,1,(const char *const[]){job_id},&r,&error)||
       (cancel&&atomic_load(cancel)))goto done;
    if(!vr_db_result_rows(r)){
        *response=strdup("{\"detail\":\"resource not found: job not found\"}");if(*response)status=404U;goto done;
    }
    if(vr_db_result_rows(r)!=1U)goto done;
    const char *severity=vr_db_result_value(r,0,0,NULL);
    if(!severity)goto done;
    if(!strcmp(severity,"1")){
        *response=strdup("{\"detail\":\"service unavailable: Bilibili receipt timestamp exceeds qualified bounds\"}");
        if(*response)status=503U;
        goto done;
    }
    if(strcmp(severity,"0"))goto done;
    size_t n=0;const char *value=vr_db_result_value(r,0,1,&n);
    if(!value||n>2U*1024U*1024U||(cancel&&atomic_load(cancel)))goto done;
    *response=malloc(n+1U);if(!*response)goto done;
    memcpy(*response,value,n);(*response)[n]=0;status=200U;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return status;
}

/* Rust list_named_accounts: public fields only, ordered by name. The DB
 * computes presence of the stored credential; no raw value reaches C. */
unsigned int vr_bilibili_accounts_read(vr_db_pool *db,const atomic_bool *cancel,char **response){
    static const char query[]=
        "WITH selected AS MATERIALIZED (SELECT id,name,is_active,check_state,last_checked_at,rotated_at,"
        "length(secrets_encrypted)>0 AS cookie_set,"
        "GREATEST(CASE WHEN name IS NULL OR is_active IS NULL OR check_state IS NULL OR secrets_encrypted IS NULL THEN 2 ELSE 0 END,"
        TS_SEVERITY("last_checked_at") "," TS_SEVERITY("rotated_at") ") AS severity "
        "FROM accounts WHERE platform='bilibili'::platform),"
        "projected AS MATERIALIZED (SELECT name,severity,CASE WHEN severity=0 THEN jsonb_build_object("
        "'id',id,'name',name,'is_active',is_active,'check_state',check_state,'cookie_set',cookie_set,"
        "'rotated_at'," TIMESTAMP("rotated_at") ",'last_checked_at'," TIMESTAMP("last_checked_at") ") END AS data FROM selected),"
        "summary AS (SELECT COALESCE(max(severity),0) AS severity,COALESCE(sum(octet_length(data::text)),0)+count(*)*2+32 AS bytes FROM projected) "
        "SELECT GREATEST(severity,CASE WHEN bytes>4194304 THEN 1 ELSE 0 END)::text,"
        "CASE WHEN severity=0 AND bytes<=4194304 THEN "
        "(SELECT jsonb_build_object('accounts',COALESCE(jsonb_agg(data ORDER BY name),'[]'::jsonb))::text FROM projected) END FROM summary";
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error error;unsigned int status=500U;
    *response=NULL;
    if((cancel&&atomic_load(cancel))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancel&&atomic_load(cancel))||!vr_db_transaction_query(tx,query,0,NULL,&r,&error)||vr_db_result_rows(r)!=1U)goto done;
    const char *severity=vr_db_result_value(r,0,0,NULL);
    if(!severity||(cancel&&atomic_load(cancel)))goto done;
    if(!strcmp(severity,"1")){
        *response=strdup("{\"detail\":\"service unavailable: Bilibili account list exceeds qualified bounds\"}");
        if(*response)status=503U;
        goto done;
    }
    if(strcmp(severity,"0"))goto done;
    size_t n=0;const char *value=vr_db_result_value(r,0,1,&n);
    if(!value||n>4U*1024U*1024U||(cancel&&atomic_load(cancel)))goto done;
    *response=malloc(n+1U);if(!*response)goto done;
    memcpy(*response,value,n);(*response)[n]=0;status=200U;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return status;
}
