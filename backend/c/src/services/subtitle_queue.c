#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_queue.h"
#include "videoroll/json.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

/* Limit queue-owned SQL only, not the shared pool or other services.
 * SQL timeout bounds DB locks/slow statements, not a broken transport;
 * the HTTP adapter executes this service off the event loop. */
static bool queue_query(vr_db_pool *db,const char *sql,int count,const char *const params[],
                        bool commit,vr_db_result **result,vr_error *e) {
    vr_db_transaction *tx=NULL;
    vr_db_result *set=NULL;
    *result=NULL;
    if (!vr_db_transaction_begin(db,&tx,e)) return false;
    if (!vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&set,e)) {
        vr_db_transaction_rollback(tx);return false;
    }
    vr_db_result_free(set);
    if (!vr_db_transaction_query(tx,sql,count,params,result,e)) {
        vr_db_transaction_rollback(tx);return false;
    }
    if (!commit) {vr_db_transaction_rollback(tx);return true;}
    if (vr_db_transaction_commit(tx,e)) return true;
    vr_db_result_free(*result);*result=NULL;return false;
}

/* Capture observed_at before reading PostgreSQL, as the original does.
 * Keep nanoseconds (Chrono's adaptive 0/3/6/9 digits) and pass exact epoch
 * components to SQL so oldest age is measured against the same instant. */
static bool observed_time(char timestamp[64],char seconds[32],char nanos[16],vr_error *e) {
    struct timespec ts;struct tm tm;
    char date[32];
    if (clock_gettime(CLOCK_REALTIME,&ts)!=0 || !gmtime_r(&ts.tv_sec,&tm) ||
        !strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%S",&tm)) {
        vr_error_set(e,VR_ERROR_INTERNAL,"broker observation time unavailable");
        return false;
    }
    int n;
    if (ts.tv_nsec==0) n=snprintf(timestamp,64,"%sZ",date);
    else if (ts.tv_nsec%1000000==0) n=snprintf(timestamp,64,"%s.%03ldZ",date,ts.tv_nsec/1000000);
    else if (ts.tv_nsec%1000==0) n=snprintf(timestamp,64,"%s.%06ldZ",date,ts.tv_nsec/1000);
    else n=snprintf(timestamp,64,"%s.%09ldZ",date,ts.tv_nsec);
    int s=snprintf(seconds,32,"%lld",(long long)ts.tv_sec);
    int f=snprintf(nanos,16,"%ld",ts.tv_nsec);
    return n>0 && n<64 && s>0 && s<32 && f>0 && f<16;
}

bool vr_subtitle_broker_snapshot(vr_db_pool *db,char **response,vr_error *e) {
    /* Eligibility and precedence from original broker_snapshot (not a claim):
     * live/external work wins over retry exhaustion; expired publish is
     * ambiguous even if exhausted; deferred jobs are not ready. */
    static const char sql[]=
        "WITH current_jobs AS ("
        " SELECT j.*, (j.state='running' AND j.lease_until>now()) AS live,"
        " (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now())) AS expired"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id"
        " JOIN tasks t ON t.id=j.task_id"
        " WHERE w.state='running' AND (w.current_stage=j.stage OR (j.stage='dubbing'"
        " AND (w.configuration->'parallel_echo'='true'::jsonb OR w.configuration->'parallel_youdub'='true'::jsonb)))"
        " AND w.generation=j.generation AND t.runtime_owner='rust' AND t.status::text<>'canceled'"
        " AND j.state IN ('pending','running','awaiting')"
        "), classified AS ("
        " SELECT *,CASE WHEN state='awaiting' THEN 'awaiting' WHEN live THEN 'active'"
        " WHEN expired AND stage='publish' THEN 'unknown' WHEN attempts>=max_attempts THEN 'exhausted'"
        " WHEN state='pending' AND available_at>now() THEN 'delayed'"
        " WHEN (state='pending' AND available_at<=now()) OR expired THEN 'ready'"
        " ELSE 'unknown' END AS bucket FROM current_jobs"
        "), grouped AS ("
        " SELECT stage AS name,COUNT(*) FILTER (WHERE bucket='ready')::bigint AS ready,"
        " COUNT(*) FILTER (WHERE bucket='active')::bigint AS active,"
        " COUNT(*) FILTER (WHERE bucket='awaiting')::bigint AS awaiting,"
        " COUNT(*) FILTER (WHERE bucket='delayed')::bigint AS delayed,"
        " COUNT(*) FILTER (WHERE bucket='unknown')::bigint AS unknown,"
        " COUNT(*) FILTER (WHERE bucket='exhausted')::bigint AS exhausted,"
        " COALESCE(SUM(attempts) FILTER (WHERE bucket='ready'),0)::bigint AS attempts,"
        " MIN(created_at) FILTER (WHERE bucket='ready') AS oldest"
        " FROM classified GROUP BY stage"
        ") SELECT jsonb_build_object('observed_at',$1::text,'worker_observed',false,'scheduler','rust-v2',"
        " 'queues',COALESCE((SELECT jsonb_agg(jsonb_build_object("
        " 'name','v2:'||name,'ready',ready,'reserved',NULL,'active',active,'unacked',0,'unacked_applicable',false,"
        " 'oldest_wait_seconds',CASE WHEN ready=0 THEN 0 WHEN oldest IS NULL THEN NULL"
        " ELSE GREATEST(0,trunc($2::numeric+$3::numeric/1000000000-extract(epoch FROM oldest)))::bigint END,"
        " 'ready_retry_attempts',attempts,'sampled_ready',ready,'scan_truncated',false,"
        " 'awaiting_external',awaiting,'delayed',delayed,'unknown_receipt',unknown,'exhausted',exhausted)"
        " ORDER BY name) FROM grouped),'[]'::jsonb),"
        " 'warnings',jsonb_build_array("
        " 'Ready 为满足阶段、代数、租约及尝试预算的待领取任务；实际领取仍受并发限制'::text,"
        " 'Active 依据有效租约，不等于独立 Worker 心跳验证；Awaiting 等待外部执行'::text,"
        " 'Rust PostgreSQL 队列没有 Celery Reserved / Unacked 计数'::text))::text";
    char timestamp[64],seconds[32],nanos[16];
    *response=NULL;
    if (!observed_time(timestamp,seconds,nanos,e)) return false;
    vr_db_result *result=NULL;
    if (!queue_query(db,sql,3,(const char *const[]){timestamp,seconds,nanos},false,&result,e)) return false;
    size_t length=0;
    const char *value=vr_db_result_rows(result)?vr_db_result_value(result,0,0,&length):NULL;
    if (value) {
        *response=malloc(length+1);
        if (*response) memcpy(*response,value,length+1);
    }
    vr_db_result_free(result);
    if (!*response) {
        vr_error_set(e,VR_ERROR_OUT_OF_MEMORY,"broker snapshot unavailable");return false;
    }
    return true;
}

#define QUEUE_JSON_MAX (4U*1024U*1024U)
static bool parse_i64(const char *s,size_t n,int64_t *out) {
    if (!s || !n) return false;
    size_t i=0;bool negative=s[0]=='-';
    if (negative || s[0]=='+') i++;
    if (i==n) return false;
    uint64_t max=negative?(uint64_t)INT64_MAX+1U:INT64_MAX,acc=0;
    for (;i<n;i++) {
        if (s[i]<'0' || s[i]>'9') return false;
        unsigned digit=(unsigned)(s[i]-'0');
        if (acc>(max-digit)/10U) return false;
        acc=acc*10U+digit;
    }
    *out=negative?(acc==(uint64_t)INT64_MAX+1U?INT64_MIN:-(int64_t)acc):(int64_t)acc;
    return true;
}
static int64_t clamp(int64_t value,int64_t min,int64_t max) {
    return value<min?min:value>max?max:value;
}
static int64_t env_integer(const char *name,int64_t fallback,int64_t min,int64_t max) {
    const char *s=getenv(name);int64_t n;
    return clamp(s && parse_i64(s,strlen(s),&n)?n:fallback,min,max);
}
static bool env_is(const char *name,const char *expected) {
    const char *s=getenv(name);return s && !strcmp(s,expected);
}
static int64_t download_limit(const vr_json_document *doc) {
    vr_json_value value=vr_json_object_get_value(doc,vr_json_root_value(doc),"max_concurrent");
    int64_t n=2,parsed;
    const char *s;size_t length;
    if (vr_json_value_i64(doc,value,&parsed) ||
        (vr_json_value_is_string(doc,value,&s,&length) && parse_i64(s,length,&parsed))) n=parsed;
    return clamp(n,1,16);
}
bool vr_subtitle_queue_settings_snapshot(vr_db_pool *db,uint32_t worker_count,
                                          char **response,vr_error *e) {
    /* One consistent read after the original committed setting update. Do not
     * confuse legacy pending inbox entries or future native jobs with leases.
     * No claims, releases or pause updates occur here. */
    static const char sql[]=
        "WITH legacy AS (SELECT COUNT(*) FILTER (WHERE status='processing' AND lease_until>now())::bigint AS active,"
        " COUNT(*) FILTER (WHERE status='pending' OR (status='processing' AND (lease_until IS NULL OR lease_until<=now())))::bigint AS pending"
        " FROM operation_inbox WHERE operation_key LIKE 'youtube-download:%'),"
        " native AS (SELECT COUNT(*) FILTER (WHERE j.state='running' AND j.lease_until>now())::bigint AS active,"
        " COUNT(*) FILTER (WHERE j.attempts<j.max_attempts AND (j.state='pending' OR"
        " (j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now()))))::bigint AS pending"
        " FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id JOIN tasks t ON t.id=j.task_id"
        " WHERE j.stage='download' AND w.state='running' AND t.runtime_owner='rust'"
        " AND t.status::text<>'canceled' AND w.current_stage=j.stage AND w.generation=j.generation AND j.state IN ('pending','running')),"
        " pause AS (SELECT COALESCE((SELECT value_json-'samples' FROM app_settings WHERE key='workflow.global_pause'),jsonb_build_object('paused',false)) AS info)"
        " SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='workflow.youtube_download_concurrency'),'null'::jsonb)::text,"
        " jsonb_build_object('scheduler','rust-v2','paused',COALESCE(pause.info->'paused'='true'::jsonb,false),"
        " 'pause_info',pause.info,'active_downloads',legacy.active+native.active,'pending_downloads',legacy.pending+native.pending)::text"
        " FROM legacy CROSS JOIN native CROSS JOIN pause";
    vr_db_result *result=NULL;
    vr_json_document *setting=NULL,*out=NULL;
    *response=NULL;
    if (!queue_query(db,sql,0,NULL,false,&result,e)) return false;
    size_t length=0;
    const char *value=vr_db_result_value(result,0,0,&length);
    bool okay=value && vr_json_parse(value,length,QUEUE_JSON_MAX,&setting,e);
    if (okay) {
        value=vr_db_result_value(result,0,1,&length);
        okay=value && vr_json_parse(value,length,QUEUE_JSON_MAX,&out,e);
    }
    int64_t slots=env_integer("VIDEOROLL_V2_DUBBING_SLOTS",1,1,2);
    int64_t cpu_extra=env_is("VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL","1") &&
        !env_is("VIDEOROLL_V2_DUBBING_BACKEND","index-echo")?
        env_integer("VIDEOROLL_V2_DUBBING_CPU_EXTRA",1,0,1):0;
    if (okay) okay=vr_json_object_set_i64(out,"download_concurrency",download_limit(setting),e) &&
        vr_json_object_set_i64(out,"dubbing_slots",slots,e) &&
        vr_json_object_set_i64(out,"dubbing_cpu_extra",cpu_extra,e) &&
        vr_json_object_set_u64(out,"subtitle_worker_slots",worker_count,e) &&
        vr_json_write(out,response,&length,e);
    vr_db_result_free(result);vr_json_document_free(setting);vr_json_document_free(out);
    return okay;
}
int vr_subtitle_queue_settings_write(vr_db_pool *db,uint32_t worker_count,
                                     const char *body,size_t length,char **response,
                                     const char **detail,vr_error *e) {
    vr_json_document *input=NULL;
    *response=NULL;*detail="internal server error";
    if (!vr_json_parse(body,length,QUEUE_JSON_MAX,&input,e)) {
        *detail="invalid JSON body";return 400;
    }
    /* Deserialize<DownloadUpdate>, not serde_json::Value. Duplicate known
     * keys, missing field and wrong type are extractor rejections before
     * the write gate. Rust's one-field struct also accepts a positional array. */
    vr_json_value root=vr_json_root_value(input),value=NULL;
    if (vr_json_value_is_object(input,root) && vr_json_object_key_count(input,"max_concurrent")==1)
        value=vr_json_object_get_value(input,root,"max_concurrent");
    else if (vr_json_value_is_array(input,root) && vr_json_value_size(input,root)>0)
        value=vr_json_array_get_value(input,root,0);
    int64_t n;
    if (!vr_json_value_i64(input,value,&n)) {
        vr_json_document_free(input);*detail="invalid download queue settings";return 422;
    }
    /* The typed sequence visitor consumes its sole valid field and treats
     * further elements as trailing syntax, not a field type error. */
    if (vr_json_value_is_array(input,root) && vr_json_value_size(input,root)>1) {
        vr_json_document_free(input);*detail="invalid JSON body";return 400;
    }
    vr_json_document_free(input);
    if (!env_is("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES","true") &&
        !env_is("VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES","1")) {
        *detail="conflict: V1 download queue settings writes disabled";return 409;
    }
    if (n<1 || n>16) {
        *detail="invalid input: simultaneous downloads must be 1..16";return 400;
    }
    char number[32];
    (void)snprintf(number,sizeof(number),"%lld",(long long)n);
    vr_db_result *result=NULL;
    /* Match Rust's single durable UPSERT and preserve version on update.
     * Snapshot is a separate read after commit, so a later concurrent write
     * may be reflected and snapshot failure does not undo the committed value. */
    if (!queue_query(db,"INSERT INTO app_settings(key,value_json,version)"
        " VALUES('workflow.youtube_download_concurrency',jsonb_build_object('max_concurrent',$1::bigint),1)"
        " ON CONFLICT(key) DO UPDATE SET value_json=EXCLUDED.value_json,updated_at=now()",
        1,(const char *const[]){number},true,&result,e)) return 500;
    vr_db_result_free(result);
    return vr_subtitle_queue_settings_snapshot(db,worker_count,response,e)?200:500;
}
