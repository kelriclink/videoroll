#define _POSIX_C_SOURCE 200809L
#include "videoroll/social_publish_read.h"
#include <stdlib.h>
#include <string.h>

/* The old facade deliberately does not expose metadata, options, last_error
 * or a sidecar response. Native batch-backed rows likewise redact response.
 * Preserve the native-only unknown mapping exactly (JSON text 'false',
 * no external ID or URL, submitted state). */
#define OLD_PROJECTION "CASE WHEN COALESCE(octet_length(s.external_id),0)::bigint+COALESCE(octet_length(s.external_url),0)<=2097152 THEN jsonb_build_object('job_id',s.id,'platform',s.platform,'state',s.state," \
    "'account_id',s.account_id,'external_id',s.external_id,'external_url',s.external_url," \
    "'sau_job_id',s.sau_job_id,'response',NULL,'attempt',s.attempt) END"
#define OLD_INVALID "(s.platform IS NULL OR s.account_id IS NULL OR s.video_key IS NULL OR s.metadata IS NULL OR s.platform_options IS NULL OR s.fingerprint IS NULL OR s.state IS NULL OR s.attempt IS NULL OR s.created_at IS NULL OR s.updated_at IS NULL)"
/* Rust decodes every selected legacy SocialIntent field before redacting it.
 * Keep hidden JSONB in PostgreSQL; prove serde Value/Chrono acceptance for a
 * bounded subset. Invalid dominates unqualified; neither yields a partial
 * DTO. Native rows decode only the SQL-built public projection. */
#define OLD_TS(field) "CASE WHEN " field " IS NULL THEN 0" \
    " WHEN NOT isfinite(" field ") THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC')>262142 THEN 2" \
    " WHEN extract(year FROM " field " AT TIME ZONE 'UTC') NOT BETWEEN 1 AND 9999 THEN 1 ELSE 0 END"
#define OLD_VALUE(field) "CASE WHEN " field " IS NULL THEN 2" \
    " WHEN octet_length(" field "::text)>262144 THEN 1" \
    " WHEN jsonb_path_exists(" field ",'strict $.**{127} ? (@.type() == \"array\" || @.type() == \"object\")')" \
    " OR jsonb_path_exists(" field ",'strict $.** ? (@.type() == \"number\" && (@ >= 2e308 || @ <= -2e308))') THEN 2" \
    " WHEN jsonb_path_exists(" field ",'strict $.** ? (@.type() == \"number\" && (@ > 1e308 || @ < -1e308))') THEN 1 ELSE 0 END"
#define OLD_SEVERITY "GREATEST(CASE WHEN " OLD_INVALID " THEN 2 ELSE 0 END," \
    "(SELECT max(" OLD_VALUE("v.node") ") FROM (VALUES(s.metadata),(s.platform_options)) AS v(node))," \
    "(SELECT max(" OLD_TS("t.stamp") ") FROM (VALUES(s.dispatched_at),(s.accepted_at)," \
    "(s.finished_at),(s.created_at),(s.updated_at)) AS t(stamp)))"
#define NATIVE_PROJECTION "CASE WHEN COALESCE(octet_length(p.external_id),0)::bigint+COALESCE(octet_length(p.external_url),0)<=2097152 THEN jsonb_build_object('job_id',p.id,'sau_job_id',p.id,'batch_id',p.batch_id," \
    "'platform',p.platform::text,'account_id',p.account_id,'state',CASE WHEN p.state::text='submitted'" \
    " AND p.response_json->>'receipt_verified'='false' AND NULLIF(p.external_id,'') IS NULL AND NULLIF(p.external_url,'') IS NULL" \
    " THEN 'unknown' ELSE p.state::text END,'external_id',p.external_id,'external_url',p.external_url,'response',NULL,'attempt',1) END"
#define NATIVE_SOURCE " FROM publish_jobs p JOIN publish_batches b ON b.id=p.batch_id AND b.task_id=p.task_id" \
    " WHERE p.task_id=$1::uuid AND b.request_json->>'runtime'='rust-mixed-v1' AND p.platform::text IN ('douyin','xiaohongshu','kuaishou')"
#define OLD_SOURCE " FROM vr2_social_publish_intents s WHERE s.task_id=$1::uuid"
static const char list_sql[]=
    "WITH old_selected AS MATERIALIZED (SELECT s.*" OLD_SOURCE " ORDER BY s.created_at DESC LIMIT 100),"
    " old_rows AS (SELECT " OLD_PROJECTION " AS data," OLD_SEVERITY " AS severity,s.created_at FROM old_selected s),"
    " native_rows AS (SELECT " NATIVE_PROJECTION " AS data,p.created_at,p.id"
    NATIVE_SOURCE " ORDER BY p.created_at DESC,p.id DESC LIMIT 100),"
    " combined AS (SELECT data,severity,0 AS family,row_number() OVER(ORDER BY created_at DESC) AS ordinal FROM old_rows"
    " UNION ALL SELECT data,0,1,row_number() OVER(ORDER BY created_at DESC,id DESC) FROM native_rows),"
    " limited AS (SELECT data,severity,family,ordinal FROM combined ORDER BY family,ordinal LIMIT 100),"
    " result AS (SELECT COALESCE(max(severity),0) AS severity,COALESCE(bool_or(data IS NULL),false) AS too_large,"
    " COALESCE(sum(octet_length(data::text)),0)+count(*)*2+2 AS bytes FROM limited)"
    " SELECT CASE WHEN severity=0 AND NOT too_large AND bytes<=2097152 THEN (SELECT COALESCE(jsonb_agg(data ORDER BY family,ordinal),'[]'::jsonb)::text FROM limited) END,severity::text FROM result";
static const char detail_sql[]=
    "WITH native_row AS (SELECT " NATIVE_PROJECTION " AS data,0 AS severity" NATIVE_SOURCE " AND p.id=$2::uuid),"
    " old_row AS (SELECT " OLD_PROJECTION " AS data," OLD_SEVERITY " AS severity"
    OLD_SOURCE " AND s.id=$2::uuid AND NOT EXISTS(SELECT 1 FROM native_row)),"
    " result AS (SELECT data::text AS body,severity FROM native_row UNION ALL SELECT data::text,severity FROM old_row)"
    " SELECT CASE WHEN severity=0 AND octet_length(body)<=2097152 THEN body END,severity::text FROM result";
static int fail(vr_error *e,int status,const char *msg){
    vr_error_set(e,status==404?VR_ERROR_NOT_FOUND:(status==501||status==503)?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,"%s",msg);return status;
}
static bool command(vr_db_transaction *tx,const char *sql,vr_error *e){
    vr_db_result *r=NULL;bool ok=vr_db_transaction_query(tx,sql,0,NULL,&r,e);vr_db_result_free(r);return ok;
}
static bool col(vr_db_result *r,size_t column,const char *v){
    size_t n=0;const char *s=vr_db_result_value(r,0,column,&n);return s&&n==strlen(v)&&!memcmp(s,v,n);
}
int vr_social_publish_read(vr_db_pool *db,const char *task,const char *job,
    const atomic_bool *cancel,char **response,vr_error *err){
    vr_db_transaction *tx=NULL;vr_db_result *r=NULL;int status=500;
    *response=NULL;vr_error_clear(err);bool detail=job&&job[0];
    const char *p[]={task,job};
    if(cancel&&atomic_load(cancel))goto done;
    if(!vr_db_transaction_begin(db,&tx,err)||!command(tx,"SET TRANSACTION READ ONLY",err)||
       !command(tx,"SET LOCAL statement_timeout='5000ms'",err)||
       !vr_db_transaction_query(tx,"SELECT EXISTS(SELECT 1 FROM tasks WHERE id=$1::uuid)",1,p,&r,err))goto done;
    if(vr_db_result_rows(r)!=1)goto done;
    if(!col(r,0,"t")){status=fail(err,404,"resource not found: task not found");goto done;}
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,detail?detail_sql:list_sql,detail?2:1,p,&r,err))goto done;
    if(!vr_db_result_rows(r)){status=fail(err,404,"resource not found: SAU native intent missing");goto done;}
    if(col(r,1,"1")){status=fail(err,503,"service unavailable: SAU hidden intent exceeds qualified decode bounds");goto done;}
    if(!col(r,1,"0"))goto done; /* original full SocialIntent decode failure */
    size_t n=0;const char *s=vr_db_result_value(r,0,0,&n);
    if(!s||n>2097152U){status=fail(err,501,"SAU intent projection exceeds validation budget");goto done;}
    if(!(*response=malloc(n+1U)))goto done;
    memcpy(*response,s,n);(*response)[n]=0;
    if(cancel&&atomic_load(cancel))goto done;
    status=200;
done:
    if(status!=200){free(*response);*response=NULL;}
    if(status==500)vr_error_set(err,VR_ERROR_INTERNAL,"internal server error");
    vr_db_result_free(r);if(tx)vr_db_transaction_rollback(tx);return status;
}
