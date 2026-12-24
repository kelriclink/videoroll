#define _POSIX_C_SOURCE 200809L
#include "videoroll/realtime_login_read.h"
#include <stdlib.h>
#include <string.h>

/* Original sau_login_native_v1::dto returns Chrono UTC 0/3/6 fractional
 * digits. The guarded SAU single-session read uses this same qualification
 * subset. No credentials, other result keys or snapshot are projected. */
#define TS(field) "to_char(" field " AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS')" \
    "||CASE WHEN to_char(" field " AT TIME ZONE 'UTC','US')='000000' THEN ''" \
    " WHEN right(to_char(" field " AT TIME ZONE 'UTC','US'),3)='000' THEN '.'||to_char(" field " AT TIME ZONE 'UTC','MS')" \
    " ELSE '.'||to_char(" field " AT TIME ZONE 'UTC','US') END||'Z'"
#define TS_SEVERITY(field) "CASE WHEN " field " IS NULL THEN 0" \
    " WHEN NOT isfinite(" field ") THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC')>262142 THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 1 ELSE 0 END"

unsigned vr_realtime_login_read(vr_db_pool *db,char **body,size_t *length,vr_error *error){
    /* Select latest before qualification, in the original VALUES platform
     * traversal order. Never look at an older fallback or emit a partial
     * batch if one selected DTO cannot be decoded. SQL validates the
     * complete selected request/result Values without transferring them. */
    static const char query[]=
        "WITH RECURSIVE selected AS MATERIALIZED ("
        " SELECT platforms.ord,session.* FROM (VALUES ('douyin',1),('xiaohongshu',2),('kuaishou',3)) AS platforms(platform,ord)"
        " CROSS JOIN LATERAL (SELECT id,request_json,result_json,created_at,completed_at FROM operation_inbox"
        " WHERE runtime_engine='rust-sau-login' AND request_json->>'platform'=platforms.platform"
        " ORDER BY created_at DESC,id DESC LIMIT 1) session),"
        " roots AS MATERIALIZED (SELECT v.node,octet_length(v.node::text) AS bytes FROM selected"
        " CROSS JOIN LATERAL (VALUES(request_json),(result_json)) AS v(node) WHERE v.node IS NOT NULL),"
        " walk(node,depth) AS (SELECT node,CASE WHEN jsonb_typeof(node) IN ('object','array') THEN 1 ELSE 0 END"
        " FROM roots WHERE bytes<=262144 UNION ALL"
        " SELECT c.node,w.depth+CASE WHEN jsonb_typeof(c.node) IN ('object','array') THEN 1 ELSE 0 END FROM walk w"
        " CROSS JOIN LATERAL (SELECT value AS node FROM jsonb_each(CASE WHEN jsonb_typeof(w.node)='object' THEN w.node ELSE '{}'::jsonb END)"
        " UNION ALL SELECT value AS node FROM jsonb_array_elements(CASE WHEN jsonb_typeof(w.node)='array' THEN w.node ELSE '[]'::jsonb END)) c"
        " WHERE w.depth<128), severity AS (SELECT GREATEST("
        " COALESCE((SELECT max(CASE WHEN bytes>262144 THEN 1 ELSE 0 END) FROM roots),0),"
        " COALESCE((SELECT max(CASE WHEN depth>=128 THEN 2 WHEN jsonb_typeof(node)='number' THEN"
        " CASE WHEN abs(node::text::numeric)>=2e308::numeric THEN 2"
        " WHEN node::text !~ '^-?(0|[1-9][0-9]*)$' OR node::text='-0'"
        " OR node::text::numeric NOT BETWEEN -9223372036854775808::numeric AND 18446744073709551615::numeric THEN 1 ELSE 0 END"
        " ELSE 0 END) FROM walk),0),"
        " COALESCE((SELECT max(GREATEST(CASE WHEN request_json IS NULL OR created_at IS NULL THEN 2 ELSE 0 END,"
        TS_SEVERITY("created_at") "," TS_SEVERITY("completed_at") ")) FROM selected),0)) AS value)"
        " SELECT severity.value::text,CASE WHEN severity.value=0 THEN"
        " (SELECT COALESCE(jsonb_agg(jsonb_build_object('id',id,'platform',request_json->'platform',"
        " 'account_name',request_json->'account_name','state',CASE WHEN jsonb_typeof(result_json->'state')='string'"
        " THEN result_json->'state' ELSE to_jsonb('starting'::text) END,'message',result_json->'message',"
        " 'browser_url',request_json->'browser_url','created_at'," TS("created_at") ",'finished_at'," TS("completed_at")
        ") ORDER BY ord),'[]'::jsonb)::text FROM selected) END FROM severity";
    if(!db||!body||!length)return 500U;
    *body=NULL;*length=0U;
    vr_db_transaction *tx=NULL;vr_db_result *result=NULL;unsigned status=500U;
    if(!vr_db_transaction_begin(db,&tx,error)||
       !vr_db_transaction_query(tx,"SET TRANSACTION READ ONLY",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    if(!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3s'",0,NULL,&result,error))goto done;
    vr_db_result_free(result);result=NULL;
    if(!vr_db_transaction_query(tx,query,0,NULL,&result,error)||vr_db_result_rows(result)!=1U)goto done;
    const char *severity=vr_db_result_value(result,0,0,NULL);
    if(!severity)goto done;
    if(!strcmp(severity,"1")){status=503U;goto done;}
    if(strcmp(severity,"0"))goto done;
    size_t n=0U;const char *value=vr_db_result_value(result,0,1,&n);
    if(!value)goto done;
    if(n>1024U*1024U){status=503U;goto done;}
    *body=strdup(value);
    if(*body){*length=n;status=200U;}
done:
    vr_db_result_free(result);
    if(tx)vr_db_transaction_rollback(tx);
    return status;
}
