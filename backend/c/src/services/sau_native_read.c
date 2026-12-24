#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_native_read.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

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

/* SQLx decodes the complete request and result into serde_json::Value,
 * even when the DTO ignores some fields. JSONB already validates JSON
 * syntax/UTF-8 and canonicalizes numeric lexemes. Scan whole text, not
 * just selected fields, with the original 127-container depth limit.
 *
 * Known out-of-f64-range numeric magnitudes (>=1e309 or >=2e308)
 * are invalid for serde_json. Other non-exact integer representations
 * are deliberately held rather than falsely qualifying decimal rounding
 * or large integer/f64 reserialization. A later known-invalid token
 * dominates a conservative hold. No allocation or recursion here. */
static unsigned int session_value_guard(const char *s,size_t n){
    unsigned int depth=0,status=200U;
    bool quote=false,escape=false;
    for(size_t i=0;i<n;i++){
        unsigned char ch=(unsigned char)s[i];
        if(quote){
            if(escape)escape=false;
            else if(ch=='\\')escape=true;
            else if(ch=='"')quote=false;
            continue;
        }
        if(ch=='"'){quote=true;continue;}
        if(ch=='{'||ch=='['){if(++depth>127U)return 500U;continue;}
        if(ch=='}'||ch==']'){if(!depth)return 500U;--depth;continue;}
        if(ch!='-'&&(ch<'0'||ch>'9'))continue;
        bool neg=ch=='-';
        size_t first=i+(neg?1U:0U),j=first;
        uint64_t accum=0,limit=neg?UINT64_C(9223372036854775808):UINT64_MAX;
        bool exact=true;
        for(;j<n&&s[j]>='0'&&s[j]<='9';j++){
            unsigned int d=(unsigned int)(s[j]-'0');
            if(accum>(limit-d)/10U)exact=false;
            if(exact)accum=accum*10U+d;
        }
        size_t digits=j-first;
        if(!digits)return 500U;
        /* PostgreSQL JSONB output is ordinary decimal, not exponent form. */
        if(digits>309U||(digits==309U&&s[first]>='2'))return 500U;
        if(neg&&digits==1U&&s[first]=='0')exact=false;
        if(j<n&&s[j]=='.'){
            exact=false;
            do{j++;}while(j<n&&s[j]>='0'&&s[j]<='9');
        }
        if(j<n&&(s[j]=='e'||s[j]=='E')){
            /* Not produced by JSONB; never claim parity for it. */
            exact=false;j++;if(j<n&&(s[j]=='+'||s[j]=='-'))j++;
            while(j<n&&s[j]>='0'&&s[j]<='9')j++;
        }
        if(!exact)status=503U;
        i=j-1U;
    }
    return quote||depth?500U:status;
}
static unsigned int session_full_guard(vr_db_result *r){
    unsigned int status=200U;
    for(size_t col=0;col<2U;col++){
        size_t n=0;
        const char *s=vr_db_result_value(r,0,col,&n);
        if(!s){
            /* Request is nonnull. Result may be truly SQL NULL; a
             * separate indicator distinguishes it from an oversized row. */
            size_t k=0;const char *flag=vr_db_result_value(r,0,col+2U,&k);
            if(col==1U&&flag&&k==1U&&flag[0]=='t')continue;
            status=503U;continue;
        }
        unsigned int v=session_value_guard(s,n);
        if(v==500U)return v;
        if(v!=200U)status=v;
    }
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
    /* Validate the post-update values (never the overwritten old result).
     * Fetch no more than 4 MiB per field, and distinguish true SQL NULL. */
    static const char full_values[]=
        "SELECT CASE WHEN octet_length(request_json::text)<=4194304 THEN request_json::text END,"
        "CASE WHEN octet_length(result_json::text)<=4194304 THEN result_json::text END,"
        "request_json IS NULL,result_json IS NULL,"
        /* PostgreSQL infinity and years > Chrono MAX_UTC's 262142 are
         * known SQLx decode failures. Other non-four-digit UTC years
         * are deliberately held, rather than claiming RFC3339 parity. */
        "CASE WHEN created_at IS NULL OR NOT isfinite(created_at) THEN 500 "
        "WHEN extract(year FROM created_at AT TIME ZONE 'UTC')>262142 THEN 500 "
        "WHEN extract(year FROM created_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 503 ELSE 200 END,"
        "CASE WHEN completed_at IS NULL THEN 200 WHEN NOT isfinite(completed_at) THEN 500 "
        "WHEN extract(year FROM completed_at AT TIME ZONE 'UTC')>262142 THEN 500 "
        "WHEN extract(year FROM completed_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 503 ELSE 200 END "
        "FROM operation_inbox "
        "WHERE id=$1::uuid AND runtime_engine='rust-sau-login'";
    if(!vr_db_transaction_query(tx,full_values,1,params,&r,&error)||vr_db_result_rows(r)!=1U)goto done;
    unsigned int guarded=session_full_guard(r);
    for(size_t col=4U;col<6U;col++){
        size_t n=0;
        const char *flag=vr_db_result_value(r,0,col,&n);
        if(!flag||n!=3U||!memcmp(flag,"500",3))guarded=500U;
        else if(guarded!=500U&&memcmp(flag,"200",3))guarded=503U;
    }
    vr_db_result_free(r);r=NULL;
    if(guarded!=200U){
        if(guarded==503U){
            *body=strdup("{\"detail\":\"service unavailable: login session JSONB or timestamp exceeds qualified conversion bounds\"}");
            if(*body)status=503U;
        }
        goto done;
    }
    if(!vr_db_transaction_query(tx,session_query,1,params,&r,&error)||vr_db_result_rows(r)!=1U)goto done;
    value=vr_db_result_value(r,0,0,&length);
    if(!value||(cancelled&&atomic_load(cancelled)))goto done;
    if(length>4U*1024U*1024U){
        *body=strdup("{\"detail\":\"service unavailable: login session DTO exceeds qualified size bound\"}");
        if(*body)status=503U;
        goto done;
    }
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

/* Typed soft-disable only. The original DELETE holds the account lock
 * until commit; active browser login takes priority over check/publish.
 * Its response is static, so never load secrets, timestamps, or whole
 * login JSONB into C. No HTTP registration until ingress qualification. */
unsigned int vr_sau_native_account_disable(vr_db_pool *db,const char *id,const atomic_bool *cancelled,char **body){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_db_result *account=NULL;
    vr_error error;unsigned int status=500U;
    const char *params[]={id},*platform,*state,*name,*value;
    const char *conflict=NULL;
    bool checking=false;
    *body=NULL;
    if(!id||(cancelled&&atomic_load(cancelled))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,"SELECT platform::text AS platform,check_state FROM accounts WHERE id=$1::uuid FOR UPDATE",1,params,&r,&error))goto done;
    if(vr_db_result_rows(r)==0U)goto missing;
    if(vr_db_result_rows(r)!=1U)goto done;
    platform=vr_db_result_value(r,0,0,NULL);
    if(!platform)goto done;
    if(strcmp(platform,"douyin")&&strcmp(platform,"xiaohongshu")&&strcmp(platform,"kuaishou"))goto missing;
    state=vr_db_result_value(r,0,1,NULL);
    if(!state)goto done;
    checking=!strcmp(state,"checking");
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,"SELECT platform::text AS platform,name FROM accounts WHERE id=$1::uuid",1,params,&account,&error)||
       vr_db_result_rows(account)!=1U)goto done;
    platform=vr_db_result_value(account,0,0,NULL);
    name=vr_db_result_value(account,0,1,NULL);
    if(!platform||!name)goto done;
    if(!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' "
       "AND status IN ('pending','processing') AND request_json->>'platform'=$1 AND request_json->>'account_name'=$2)",
       2,(const char *const[]){platform,name},&r,&error)||vr_db_result_rows(r)!=1U)goto done;
    value=vr_db_result_value(r,0,0,NULL);
    if(!value)goto done;
    if(!strcmp(value,"t")){conflict="{\"detail\":\"conflict: account is busy; wait for browser login\"}";goto busy;}
    if(strcmp(value,"f"))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE account_id=$1::uuid AND state::text='submitting')",1,params,&r,&error)||
       vr_db_result_rows(r)!=1U)goto done;
    value=vr_db_result_value(r,0,0,NULL);
    if(!value||(strcmp(value,"t")&&strcmp(value,"f")))goto done;
    if(checking||!strcmp(value,"t")){conflict="{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";goto busy;}
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,"UPDATE accounts SET is_active=false,secrets_encrypted='',check_state='unchecked',last_check_message=NULL WHERE id=$1::uuid",1,params,&r,&error)||
       (cancelled&&atomic_load(cancelled)))goto done;
    *body=strdup("{\"ok\":true}");
    if(!*body)goto done;
    if(!vr_db_transaction_commit(tx,&error)){tx=NULL;goto done;}
    tx=NULL;status=200U;goto done;
missing:
    *body=strdup("{\"detail\":\"resource not found: social account not found\"}");
    if(*body)status=404U;
    goto done;
busy:
    *body=strdup(conflict);
    if(*body)status=409U;
done:
    vr_db_result_free(account);vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    if(status==500U){free(*body);*body=NULL;}
    return status;
}
