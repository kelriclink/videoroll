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
static const char session_query[]=
        "SELECT jsonb_build_object('id',id,'platform',request_json->'platform',"
        "'account_name',request_json->'account_name','state',CASE WHEN "
        "jsonb_typeof(result_json->'state')='string' THEN result_json->'state' ELSE to_jsonb('starting'::text) END,"
        "'message',result_json->'message','browser_url',request_json->'browser_url',"
        "'created_at'," TS("created_at") ",'finished_at'," TS("completed_at") ")::text "
        "FROM operation_inbox WHERE id=$1::uuid AND runtime_engine='rust-sau-login'";

unsigned int vr_sau_native_session(vr_db_pool *db,const char *id,const atomic_bool *cancelled,char **body){
    *body=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error error;unsigned int status=500U;
    if(!id||(cancelled&&atomic_load(cancelled))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,session_query,1,(const char *const[]){id},&r,&error))goto done;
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

/* Rust login::cancel, typed transaction only. The raw HTTP mutation ingress
 * is not qualified: do not dispatch this function from any HTTP route. */
unsigned int vr_sau_native_session_cancel(vr_db_pool *db,const char *id,const atomic_bool *cancelled,char **body){
    static const char lock[]="SELECT status FROM operation_inbox WHERE id=$1::uuid AND runtime_engine='rust-sau-login' FOR UPDATE";
    static const char pending[]="UPDATE operation_inbox SET status='completed',result_json='{\"state\":\"canceled\",\"message\":\"login canceled\"}'::jsonb,completed_at=now(),updated_at=now() WHERE id=$1::uuid";
    static const char processing[]="UPDATE operation_inbox SET result_json='{\"state\":\"canceling\",\"message\":\"login canceled\"}'::jsonb,updated_at=now() WHERE id=$1::uuid";
    *body=NULL;
    unsigned int status=500U;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error error;
    const char *const params[]={id};
    if(!id||(cancelled&&atomic_load(cancelled))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,lock,1,params,&r,&error))goto done;
    if(vr_db_result_rows(r)==0U){
        *body=strdup("{\"detail\":\"resource not found: login session not found\"}");
        if(*body)status=404U;
        goto done;
    }
    if(vr_db_result_rows(r)!=1U)goto done;
    size_t length=0;
    const char *value=vr_db_result_value(r,0,0,&length);
    if(!value)goto done;
    const char *update=NULL;
    if(length==7U&&!memcmp(value,"pending",7))update=pending;
    if(length==10U&&!memcmp(value,"processing",10))update=processing;
    vr_db_result_free(r);r=NULL;
    if(cancelled&&atomic_load(cancelled))goto done;
    if(update){
        unsigned long rows=0;
        if(!vr_db_transaction_query(tx,update,1,params,&r,&error)||
           !vr_db_result_affected_rows(r,&rows)||rows!=1UL)goto done;
        vr_db_result_free(r);r=NULL;
    }
    if(!vr_db_transaction_query(tx,session_query,1,params,&r,&error)||vr_db_result_rows(r)!=1U)goto done;
    value=vr_db_result_value(r,0,0,&length);
    if(!value||length>4U*1024U*1024U||(cancelled&&atomic_load(cancelled)))goto done;
    *body=strdup(value);
    if(!*body)goto done;
    /* Commit consumes transaction, on either result. Never return failed
     * commit's speculative DTO to the caller. */
    if(!vr_db_transaction_commit(tx,&error)){tx=NULL;goto done;}
    tx=NULL;status=200U;
done:
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);
    if(status==500U){free(*body);*body=NULL;}
    return status;
}
