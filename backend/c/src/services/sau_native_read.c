#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_native_read.h"
#include <stdlib.h>
#include <string.h>

/* Same chrono UTC fractional precision at PostgreSQL timestamp resolution:
 * 0/3/6 digits, Z suffix. SQL null remains JSON null. */
#define TS(field) "to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
    "||CASE WHEN to_char(" field " AT TIME ZONE 'UTC','US')='000000' THEN ''" \
    " WHEN right(to_char(" field " AT TIME ZONE 'UTC','US'),3)='000' THEN '.'||to_char(" field " AT TIME ZONE 'UTC','MS')" \
    " ELSE '.'||to_char(" field " AT TIME ZONE 'UTC','US') END||'Z'"

unsigned int vr_sau_native_accounts(vr_db_pool *db,const char *platform,const atomic_bool *cancelled,char **body){
    static const char query[]=
        "SELECT COALESCE(jsonb_agg(jsonb_build_object('id',id,'platform',platform::text,'name',name,"
        "'is_active',is_active,'check_state',check_state,'last_checked_at'," TS("last_checked_at")
        ",'last_check_message',last_check_message,'rotated_at'," TS("rotated_at")
        ") ORDER BY platform::text,name),'[]'::jsonb)::text "
        "FROM accounts WHERE platform::text IN ('douyin','xiaohongshu','kuaishou') "
        "AND ($1::text IS NULL OR platform::text=$1)";
    *body=NULL;
    if(platform&&strcmp(platform,"douyin")&&strcmp(platform,"xiaohongshu")&&strcmp(platform,"kuaishou")){
        *body=strdup("{\"detail\":\"invalid input: unsupported social platform\"}");return *body?400U:500U;
    }
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error error;unsigned int status=500U;
    if((cancelled&&atomic_load(cancelled))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,query,1,(const char *const[]){platform},&r,&error)||
       vr_db_result_rows(r)!=1U)goto done;
    size_t length=0;
    const char *value=vr_db_result_value(r,0,0,&length);
    if(!value||length>4U*1024U*1024U||(cancelled&&atomic_load(cancelled)))goto done;
    *body=strdup(value);if(*body)status=200U;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return status;
}

/* Original Rust login::get selects by UUID AND engine; it never checks
 * login enablement or accesses account credentials. Only the public DTO
 * members are projected; request snapshot and other result fields stay in DB. */
unsigned int vr_sau_native_session(vr_db_pool *db,const char *id,const atomic_bool *cancelled,char **body){
    static const char query[]=
        "SELECT jsonb_build_object('id',id,'platform',request_json->'platform',"
        "'account_name',request_json->'account_name','state',CASE WHEN "
        "jsonb_typeof(result_json->'state')='string' THEN result_json->'state' ELSE to_jsonb('starting'::text) END,"
        "'message',result_json->'message','browser_url',request_json->'browser_url',"
        "'created_at'," TS("created_at") ",'finished_at'," TS("completed_at") ")::text "
        "FROM operation_inbox WHERE id=$1::uuid AND runtime_engine='rust-sau-login'";
    *body=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error error;unsigned int status=500U;
    if(!id||(cancelled&&atomic_load(cancelled))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,query,1,(const char *const[]){id},&r,&error))goto done;
    if(vr_db_result_rows(r)==0U){
        *body=strdup("{\"detail\":\"resource not found: login session not found\"}");
        if(*body)status=404U;
        goto done;
    }
    size_t length=0;const char *value=vr_db_result_value(r,0,0,&length);
    if(!value||length>4U*1024U*1024U||(cancelled&&atomic_load(cancelled)))goto done;
    *body=strdup(value);if(*body)status=200U;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    return status;
}
