#define _POSIX_C_SOURCE 200809L
#include "videoroll/subtitle_queue.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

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
    if (!vr_db_query_params(db,sql,3,(const char *const[]){timestamp,seconds,nanos},&result,e)) return false;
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
