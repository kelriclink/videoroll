#define _POSIX_C_SOURCE 200809L
#include "videoroll/sau_native_read.h"
#include "videoroll/management.h"
#include <unicode/utf8.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* Same chrono UTC fractional precision at PostgreSQL timestamp resolution:
 * 0/3/6 digits, Z suffix. SQL null remains JSON null. */
#define TS(field) "to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
    "||CASE WHEN to_char(" field " AT TIME ZONE 'UTC','US')='000000' THEN ''" \
    " WHEN right(to_char(" field " AT TIME ZONE 'UTC','US'),3)='000' THEN '.'||to_char(" field " AT TIME ZONE 'UTC','MS')" \
    " ELSE '.'||to_char(" field " AT TIME ZONE 'UTC','US') END||'Z'"

/* Severity ordering is independent of HTTP status numbers: an invalid
 * Chrono value dominates a merely unqualified valid year. Only nullable
 * public account timestamps are examined, never credentials. */
#define ACCOUNT_TS_SEVERITY(field) "CASE WHEN " field " IS NULL THEN 0" \
    " WHEN NOT isfinite(" field ") THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC')>262142 THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 1 ELSE 0 END"

unsigned int vr_sau_native_accounts(vr_db_pool *db,const char *platform,const atomic_bool *cancelled,char **body){
    static const char query[]=
        "WITH selected AS MATERIALIZED (SELECT id,platform,name,is_active,check_state,last_checked_at,last_check_message,rotated_at,"
        "GREATEST(" ACCOUNT_TS_SEVERITY("last_checked_at") "," ACCOUNT_TS_SEVERITY("rotated_at") ") AS severity "
        "FROM accounts WHERE platform::text IN ('douyin','xiaohongshu','kuaishou') "
        "AND ($1::text IS NULL OR platform::text=$1)) "
        "SELECT COALESCE(max(severity),0)::text,"
        "CASE WHEN COALESCE(max(severity),0)=0 THEN COALESCE(jsonb_agg(jsonb_build_object('id',id,'platform',platform::text,'name',name,"
        "'is_active',is_active,'check_state',check_state,'last_checked_at'," TS("last_checked_at")
        ",'last_check_message',last_check_message,'rotated_at'," TS("rotated_at")
        ") ORDER BY platform::text,name) FILTER (WHERE severity=0),'[]'::jsonb)::text END "
        "FROM selected";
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
    const char *severity=vr_db_result_value(r,0,0,NULL);
    if(!severity||(cancelled&&atomic_load(cancelled)))goto done;
    if(!strcmp(severity,"1")){
        *body=strdup("{\"detail\":\"service unavailable: account timestamp exceeds qualified conversion bounds\"}");
        if(*body)status=503U;
        goto done;
    }
    if(strcmp(severity,"0"))goto done;
    size_t length=0;
    const char *value=vr_db_result_value(r,0,1,&length);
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

/* GET must validate the entire stored serde_json Value, but unlike the
 * mutation receipt helper it never transfers raw request/result JSONB into
 * C. Traverse bounded values inside PostgreSQL; one snapshot supplies both
 * severity and the original public DTO. 256 KiB per value is intentionally
 * tighter than the lexical mutation guard because recursive SQL may
 * materialize ancestors. A depth-128 container is terminal invalid. */
static const char session_read_query[]=
    "WITH RECURSIVE selected AS MATERIALIZED (SELECT id,request_json,result_json,created_at,completed_at "
    "FROM operation_inbox WHERE id=$1::uuid AND runtime_engine='rust-sau-login'),"
    "roots AS MATERIALIZED (SELECT v.node,octet_length(v.node::text) AS bytes FROM selected "
    "CROSS JOIN LATERAL (VALUES(request_json),(result_json)) AS v(node) WHERE v.node IS NOT NULL),"
    "walk(node,depth) AS (SELECT node,CASE WHEN jsonb_typeof(node) IN ('object','array') THEN 1 ELSE 0 END "
    "FROM roots WHERE bytes<=262144 UNION ALL "
    "SELECT c.node,w.depth+CASE WHEN jsonb_typeof(c.node) IN ('object','array') THEN 1 ELSE 0 END FROM walk w "
    "CROSS JOIN LATERAL ("
    "SELECT value AS node FROM jsonb_each(CASE WHEN jsonb_typeof(w.node)='object' THEN w.node ELSE '{}'::jsonb END) "
    "UNION ALL SELECT value AS node FROM jsonb_array_elements(CASE WHEN jsonb_typeof(w.node)='array' THEN w.node ELSE '[]'::jsonb END)"
    ") c WHERE w.depth<128),"
    "severity AS (SELECT GREATEST("
    "COALESCE((SELECT max(CASE WHEN bytes>262144 THEN 1 ELSE 0 END) FROM roots),0),"
    "COALESCE((SELECT max(CASE WHEN depth>=128 THEN 2 WHEN jsonb_typeof(node)='number' THEN "
    "CASE WHEN abs(node::text::numeric)>=2e308::numeric THEN 2 "
    "WHEN node::text !~ '^-?(0|[1-9][0-9]*)$' OR node::text='-0' "
    "OR node::text::numeric NOT BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric THEN 1 ELSE 0 END "
    "ELSE 0 END) FROM walk),0),"
    "CASE WHEN request_json IS NULL OR created_at IS NULL THEN 2 ELSE 0 END,"
    ACCOUNT_TS_SEVERITY("created_at") "," ACCOUNT_TS_SEVERITY("completed_at") ") AS value FROM selected) "
    "SELECT severity.value::text,CASE WHEN severity.value=0 THEN jsonb_build_object('id',id,'platform',request_json->'platform',"
    "'account_name',request_json->'account_name','state',CASE WHEN "
    "jsonb_typeof(result_json->'state')='string' THEN result_json->'state' ELSE to_jsonb('starting'::text) END,"
    "'message',result_json->'message','browser_url',request_json->'browser_url',"
    "'created_at'," TS("created_at") ",'finished_at'," TS("completed_at") ")::text END "
    "FROM selected CROSS JOIN severity";

unsigned int vr_sau_native_session(vr_db_pool *db,const char *id,const atomic_bool *cancelled,char **body){
    *body=NULL;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;vr_error error;unsigned int status=500U;
    if(!id||(cancelled&&atomic_load(cancelled))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,session_read_query,1,(const char *const[]){id},&r,&error))goto done;
    if(vr_db_result_rows(r)==0U){
        *body=strdup("{\"detail\":\"resource not found: login session not found\"}");
        if(*body)status=404U;
        goto done;
    }
    if(vr_db_result_rows(r)!=1U)goto done;
    const char *severity=vr_db_result_value(r,0,0,NULL);
    if(!severity||(cancelled&&atomic_load(cancelled)))goto done;
    if(!strcmp(severity,"1")){
        *body=strdup("{\"detail\":\"service unavailable: login session JSONB or timestamp exceeds qualified conversion bounds\"}");
        if(*body)status=503U;
        goto done;
    }
    if(strcmp(severity,"0"))goto done;
    size_t length=0;const char *value=vr_db_result_value(r,0,1,&length);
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

/* Full final receipt decode/qualification shared by typed start and cancel. */
static unsigned int session_receipt(vr_db_transaction *tx,const char *id,const atomic_bool *cancelled,char **body,vr_error *error){
    vr_db_result *r=NULL;unsigned int status=500U;size_t length=0;const char *value=NULL;
    const char *params[]={id};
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
    if(!vr_db_transaction_query(tx,full_values,1,params,&r,error)||vr_db_result_rows(r)!=1U)goto done;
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
    if(!vr_db_transaction_query(tx,session_query,1,params,&r,error)||vr_db_result_rows(r)!=1U)goto done;
    value=vr_db_result_value(r,0,0,&length);
    if(!value||(cancelled&&atomic_load(cancelled)))goto done;
    if(length>4U*1024U*1024U){
        *body=strdup("{\"detail\":\"service unavailable: login session DTO exceeds qualified size bound\"}");
        if(*body)status=503U;
        goto done;
    }
    *body=strdup(value);
    if(!*body)goto done;
    status=200U;
done:
    vr_db_result_free(r);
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
    status=session_receipt(tx,id,cancelled,body,&error);
    if(status!=200U)goto done;
    status=500U;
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

static bool ascii_alnum(unsigned char c){
    return (c>='0'&&c<='9')||(c>='a'&&c<='z')||(c>='A'&&c<='Z');
}
static bool trim_ascii(const char *raw,char out[65],bool name){
    size_t at=0,n=0;
    if(!raw||!vr_management_trim_unicode_space(raw,strlen(raw),&at,&n)||!n||n>64U)return false;
    for(size_t i=0;i<n;i++){
        unsigned char c=(unsigned char)raw[at+i];
        if(name&&(!ascii_alnum(c)&&(!i||(c!='.'&&c!='_'&&c!='-'))))return false;
        if(!name&&(c>='A'&&c<='Z'))c=(unsigned char)(c-'A'+'a');
        out[i]=(char)c;
    }
    out[n]='\0';return true;
}
static bool login_url(const char *s){
    if(!s||strncmp(s,"/social-login/",14U)||strchr(s,'\\'))return false;
    size_t n=strlen(s);
    /* Explicit conservative size bound for fixture-safe config only. */
    if(n>4096U)return false;
    int32_t i=0;
    while(i<(int32_t)n){
        UChar32 cp;U8_NEXT((const uint8_t *)s,i,(int32_t)n,cp);
        if(cp<0||cp<=31||(cp>=127&&cp<=159))return false;
    }
    return true;
}
static int bool_row(vr_db_result *r){
    const char *v=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    return !v?-1:!strcmp(v,"t")?1:!strcmp(v,"f")?0:-1;
}

/* Actual Rust admission, not the browser/runtime. Caller supplies already
 * decoded NUL-free typed strings and an explicitly enabled validated config.
 * This remains dormant; no worker and no HTTP registration. */
unsigned int vr_sau_native_session_start(vr_db_pool *db,bool enabled,const char *raw_platform,const char *raw_name,
    const char *url,const atomic_bool *cancelled,char **body){
    static const char default_url[]="/social-login/vnc.html?autoconnect=1&resize=scale&path=/social-login/websockify";
    char p[65],n[65],key[180],id[37];
    const char *detail=NULL;unsigned int status=500U;
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL,*account=NULL;vr_error error;char *snapshot=NULL;
    *body=NULL;
    if(!enabled){detail="{\"detail\":\"conflict: native SAU browser login not explicitly enabled\"}";status=409U;goto response;}
    if(!trim_ascii(raw_platform,p,false)||(strcmp(p,"douyin")&&strcmp(p,"xiaohongshu")&&strcmp(p,"kuaishou"))){
        detail="{\"detail\":\"invalid input: unsupported social platform\"}";status=400U;goto response;
    }
    if(!trim_ascii(raw_name,n,true)){detail="{\"detail\":\"invalid input: invalid account name\"}";status=400U;goto response;}
    if(!url)url=default_url;
    if(!login_url(url)){detail="{\"detail\":\"service unavailable: login config URL outside qualified bounds\"}";status=503U;goto response;}
    if((cancelled&&atomic_load(cancelled))||!vr_db_transaction_begin(db,&tx,&error)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended('videoroll:sau-login-global',0))",0,NULL,&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox WHERE runtime_engine='rust-sau-login' AND status IN ('pending','processing'))",0,NULL,&r,&error))goto done;
    int active=bool_row(r);
    if(active<0)goto done;
    if(active){detail="{\"detail\":\"conflict: another browser login session is already active\"}";goto conflict;}
    vr_db_result_free(r);r=NULL;
    int k=snprintf(key,sizeof(key),"videoroll:sau-account:%s:%s",p,n);
    if(k<0||(size_t)k>=sizeof(key)||!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtextextended($1,0))",1,(const char *const[]){key},&r,&error))goto done;
    vr_db_result_free(r);r=NULL;
    if((cancelled&&atomic_load(cancelled))||
       !vr_db_transaction_query(tx,"SELECT id::text,check_state FROM accounts WHERE platform::text=$1 AND name=$2 FOR UPDATE",2,(const char *const[]){p,n},&account,&error))goto done;
    size_t count=vr_db_result_rows(account);
    if(count>1U)goto done;
    if(count==1U){
        const char *aid=vr_db_result_value(account,0,0,NULL),*check=vr_db_result_value(account,0,1,NULL);
        if(!aid||!check)goto done;
        /* Re-select locked account's platform/name as in account_busy.
         * Only SQL predicate consumes request JSONB; credentials never read. */
        if(!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM operation_inbox o JOIN accounts a ON a.id=$1::uuid "
            "WHERE o.runtime_engine='rust-sau-login' AND o.status IN ('pending','processing') AND o.request_json->>'platform'=a.platform::text AND o.request_json->>'account_name'=a.name)",1,(const char *const[]){aid},&r,&error))goto done;
        int busy=bool_row(r);
        if(busy<0)goto done;
        if(busy){detail="{\"detail\":\"conflict: account is busy; wait for browser login\"}";goto conflict;}
        vr_db_result_free(r);r=NULL;
        if(!vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM publish_jobs WHERE account_id=$1::uuid AND state::text='submitting')",1,(const char *const[]){aid},&r,&error))goto done;
        busy=bool_row(r);
        if(busy<0)goto done;
        if(busy||!strcmp(check,"checking")){detail="{\"detail\":\"conflict: account is busy; wait for the current check or publish job\"}";goto conflict;}
        if(!strcmp(check,"queued")){detail="{\"detail\":\"conflict: account has a queued check\"}";goto conflict;}
        vr_db_result_free(r);r=NULL;
        if(!vr_db_transaction_query(tx,"SELECT CASE WHEN rotated_at IS NULL THEN 200 WHEN NOT isfinite(rotated_at) THEN 500 "
            "WHEN extract(year FROM rotated_at AT TIME ZONE 'UTC')>262142 THEN 500 WHEN extract(year FROM rotated_at AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 503 ELSE 200 END,"
            "jsonb_build_object('id',id,'rotated_at'," TS("rotated_at") ",'is_active',is_active,'check_state',check_state)::text FROM accounts WHERE id=$1::uuid",
            1,(const char *const[]){aid},&r,&error)||vr_db_result_rows(r)!=1U)goto done;
        const char *guard=vr_db_result_value(r,0,0,NULL),*value=vr_db_result_value(r,0,1,NULL);
        if(!guard||!value)goto done;
        if(!strcmp(guard,"503")){status=503U;detail="{\"detail\":\"service unavailable: login snapshot timestamp exceeds qualified conversion bounds\"}";goto response;}
        if(strcmp(guard,"200"))goto done;
        snapshot=strdup(value);
        vr_db_result_free(r);r=NULL;
    }else snapshot=strdup("null");
    if(!snapshot||(cancelled&&atomic_load(cancelled)))goto done;
    /* SQL generates one v4 UUID (materialized CTE), used for both identity and key. */
    if(!vr_db_transaction_query(tx,"WITH fresh AS MATERIALIZED (SELECT gen_random_uuid() AS id) "
        "INSERT INTO operation_inbox(id,operation_key,runtime_engine,status,request_json,result_json) "
        "SELECT id,'sau-login:'||id::text,'rust-sau-login','pending',jsonb_build_object('platform',$1::text,'account_name',$2::text,'browser_url',$3::text,'snapshot',$4::jsonb),"
        "'{\"state\":\"starting\",\"message\":null}'::jsonb FROM fresh RETURNING id::text",4,(const char *const[]){p,n,url,snapshot},&r,&error)||vr_db_result_rows(r)!=1U)goto done;
    const char *uuid=vr_db_result_value(r,0,0,NULL);
    if(!uuid||strlen(uuid)!=36U)goto done;
    memcpy(id,uuid,37U);
    vr_db_result_free(r);r=NULL;
    status=session_receipt(tx,id,cancelled,body,&error);
    if(status!=200U)goto done;
    status=500U;
    if(!vr_db_transaction_commit(tx,&error)){tx=NULL;goto done;}
    tx=NULL;status=200U;goto done;
conflict:
    status=409U;
response:
    *body=strdup(detail);
    if(!*body)status=500U;
done:
    free(snapshot);vr_db_result_free(account);vr_db_result_free(r);
    if(tx)vr_db_transaction_rollback(tx);
    if(status==500U){free(*body);*body=NULL;}
    return status;
}
