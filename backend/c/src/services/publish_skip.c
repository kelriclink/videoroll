#include "videoroll/publish_skip.h"
#include "render_skip_sql.h"

#include <string.h>

#define PUBLISH_SKIP "automatic publishing has no enabled platform targets"
#define CLEANUP_SKIP "no verified completed publishing batch; retain the video for review"
#define REMOTE_AUTO_BLOCK "auto_publish_blocked:remote_p1_skip_only: automatic publishing of remote P1 is not supported; set this workflow's auto_publish to false to finish without publishing and retain the video for manual review"

/* Deliberately limited to untouched ordinary operations. Enabled remote P1
 * only receives an actionable block, never a publish lease or a skip receipt.
 * Do not claim legacy, manual, stale generation or uncertain publication work. */
static const char candidate_prefix[] =
    "SELECT j.id,w.id,t.id,w.generation,j.stage,d.status,policy.enabled FROM vr2_workflows w"
    " JOIN tasks t ON t.id=w.task_id JOIN operation_inbox j ON j.workflow_id=w.id"
    " AND j.task_id=t.id AND j.generation=w.generation AND j.runtime_engine='rust-v2'"
    " JOIN vr2_jobs r ON r.workflow_id=w.id AND r.task_id=t.id AND r.generation=w.generation"
    " AND r.stage='render' AND r.state='succeeded'"
    " JOIN operation_inbox d ON d.workflow_id=w.id AND d.task_id=t.id AND d.generation=w.generation"
    " AND d.stage='dubbing' AND d.runtime_engine='rust-v2' AND d.external_ticket IS NULL"
    " AND (d.status='succeeded' OR (d.status='failed' AND w.configuration->'parallel_youdub'='true'::jsonb))"
    " CROSS JOIN LATERAL (SELECT COALESCE(w.configuration->'auto_publish_platforms',"
    " (SELECT value_json->'auto_publish_platforms' FROM app_settings WHERE key='subtitle.auto_profile'),'[]'::jsonb) AS v) targets"
    " CROSS JOIN LATERAL (SELECT COALESCE(CASE WHEN jsonb_typeof(w.configuration->'auto_publish')='boolean'"
    " THEN w.configuration->'auto_publish' END,(SELECT value_json->'auto_publish' FROM app_settings"
    " WHERE key='subtitle.auto_profile')) AS enabled) policy"
    " WHERE ($1::uuid IS NULL OR j.id=$1::uuid) AND w.state='running' AND w.current_stage=j.stage"
    " AND (policy.enabled='false'::jsonb OR (policy.enabled='true'::jsonb AND j.stage='publish' AND r.external_ticket IS NOT NULL))"
    " AND t.status='rendered' AND t.runtime_owner='rust'"
    " AND t.stopped_status IS NULL AND CASE WHEN jsonb_typeof(targets.v)='array' THEN jsonb_array_length(targets.v)<=4"
    " AND NOT EXISTS(SELECT 1 FROM jsonb_array_elements(targets.v) p(v) WHERE p.v NOT IN"
    " (to_jsonb('bilibili'::text),to_jsonb('douyin'::text),to_jsonb('xiaohongshu'::text),to_jsonb('kuaishou'::text))) ELSE false END"
    " AND NOT(w.configuration ?| ARRAY['after_render_publish','after_render_input','manual_dub_request',"
    " 'manual_dub_operation_key','bilibili_direct_v1','bilibili_auto_job_id','auto_publish_dubbing_job_id',"
    " 'p1_first','post_publish_p2','post_publish_auto_append','source_recovery','historical_adoption',"
    " 'subtitle_resume_plan','selective_retranslate','manual_download_only','manual_download_enqueued'])"
    " AND NOT COALESCE(w.configuration->'parallel_echo'='true'::jsonb,false)"
    " AND j.operation_key='vr2:'||w.id::text||':'||j.stage||':'||w.generation::text AND j.status='pending'"
    " AND j.available_at<=now() AND j.attempt_count=0 AND j.external_ticket IS NULL AND j.lease_token IS NULL"
    " AND j.lease_owner IS NULL AND j.lease_until IS NULL AND j.started_at IS NULL AND j.finished_at IS NULL"
    " AND j.completed_at IS NULL AND j.heartbeat_at IS NULL AND (j.last_error IS NULL OR (j.stage='publish' AND starts_with(j.last_error,'auto_publish_blocked:'))) AND j.recovery_count=0"
    " AND j.restart_token IS NULL AND j.request_json='{}' AND COALESCE(j.result_json,'{}')='{}'"
    " AND ((j.stage='publish' AND j.max_attempts=1 AND NOT EXISTS(SELECT 1 FROM operation_inbox c"
    " WHERE c.workflow_id=w.id AND c.stage='cleanup')) OR (j.stage='cleanup' AND j.max_attempts=5"
    " AND EXISTS(SELECT 1 FROM operation_inbox p WHERE p.workflow_id=w.id AND p.task_id=t.id"
    " AND p.generation=w.generation AND p.stage='publish' AND p.runtime_engine='rust-v2'"
    " AND p.operation_key='vr2:'||w.id::text||':publish:'||w.generation::text AND p.status='succeeded'"
    " AND p.external_ticket IS NULL AND p.result_json=jsonb_build_object('skipped','" PUBLISH_SKIP "'))))"
    " AND NOT EXISTS(SELECT 1 FROM pipeline_runs n WHERE n.task_id=t.id AND n.id<>w.id"
    " AND (n.generation>w.generation OR n.engine<>'rust-v2'))"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs p WHERE p.task_id=t.id)"
    " AND NOT EXISTS(SELECT 1 FROM publish_batches p WHERE p.task_id=t.id)"
    " AND NOT EXISTS(SELECT 1 FROM operation_inbox p WHERE p.task_id=t.id AND p.stage IN ('publish','cleanup')"
    " AND (p.workflow_id IS DISTINCT FROM w.id OR p.generation IS DISTINCT FROM w.generation"
    " OR (p.stage=j.stage AND p.id<>j.id)))"
    " AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.job_id=j.id AND e.kind IN"
    " ('job.claimed','job.succeeded','job.awaiting','job.failed_attempt'))";
static const char candidate_tail[] =
    " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause' AND value_json->'paused'='true')"
    VR_SKIP_RENDER_EVIDENCE(" FOR SHARE OF x,a,o,b SKIP LOCKED")
    " ORDER BY t.priority DESC,j.available_at,j.id LIMIT 1 FOR UPDATE OF t,w,j,r,d SKIP LOCKED";

/* Receipt, next stage and both events commit together, or none do. A
 * duplicate cleanup key fails instead of adopting someone else's job. */
static const char complete_sql[] =
    "WITH done AS (UPDATE vr2_jobs SET state='succeeded',last_error=NULL,attempts=attempts+1,started_at=now(),finished_at=now(),"
    " updated_at=now(),result=jsonb_build_object('skipped',$6::text) WHERE id=$1::uuid AND workflow_id=$2::uuid"
    " AND task_id=$3::uuid AND generation=$4::int AND stage=$5 AND state='pending' AND attempts=0"
    " RETURNING id,workflow_id,task_id,generation,stage,result,attempts),"
    " claimed AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
    " SELECT gen_random_uuid(),workflow_id,id,'job.claimed',jsonb_build_object('stage',stage,'attempts',attempts,"
    " 'previous_state','pending','previous_lease_until',NULL,'lease_token',gen_random_uuid(),'host',NULL,'boot_id',NULL) FROM done),"
    " succeeded AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
    " SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage',stage,'result',result) FROM done),"
    " next AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
    " SELECT gen_random_uuid(),workflow_id,task_id,'cleanup',generation,'vr2:'||workflow_id::text||':cleanup:'||generation::text,"
    " '{}'::jsonb,5,'rust-v2' FROM done WHERE stage='publish' RETURNING id),"
    " advanced AS (UPDATE vr2_workflows w SET current_stage='cleanup',updated_at=now(),"
    " state=CASE WHEN d.stage='cleanup' THEN 'succeeded' ELSE w.state END FROM done d WHERE w.id=d.workflow_id"
    " AND w.task_id=d.task_id AND w.generation=d.generation AND w.state='running' AND w.current_stage=d.stage"
    " RETURNING w.id,d.id AS job_id,d.stage),"
    " completed AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
    " SELECT gen_random_uuid(),id,job_id,'workflow.succeeded',CASE WHEN $7='failed'"
    " THEN jsonb_build_object('warning','parallel_youdub_failed') ELSE '{}'::jsonb END FROM advanced WHERE stage='cleanup')"
    " SELECT id FROM advanced";

bool vr_publish_skip_tick(vr_db_pool *db, bool *worked, vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_db_result *gate=NULL,*first=NULL,*locked=NULL,*done=NULL;
    char candidate_sql[sizeof(candidate_prefix)+sizeof(candidate_tail)-1];
    memcpy(candidate_sql,candidate_prefix,sizeof(candidate_prefix)-1);
    memcpy(candidate_sql+sizeof(candidate_prefix)-1,candidate_tail,sizeof(candidate_tail));
    bool ok=false, changed=false;
    if (worked) *worked=false;
    if (!db || !worked) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"missing publish skip argument");return false;
    }
    if (!vr_db_transaction_begin(db,&tx,error) ||
        !vr_db_transaction_query(tx,"SELECT set_config('lock_timeout','500ms',true),"
         "set_config('statement_timeout','3s',true),pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
         0,NULL,&gate,error)) goto out;
    if (strcmp(vr_db_result_value(gate,0,2,NULL),"t")) goto commit;
    if (!vr_db_transaction_query(tx,candidate_sql,1,(const char *[]){NULL},&first,error)) goto out;
    if (!vr_db_result_rows(first)) goto commit;
    const char *id=vr_db_result_value(first,0,0,NULL);
    if (!vr_db_transaction_query(tx,candidate_sql,1,&id,&locked,error)) goto out;
    if (!vr_db_result_rows(locked)) goto commit;
    if (!strcmp(vr_db_result_value(locked,0,6,NULL),"true")) {
        /* Skip-only is the supported remote path. Do not silently strand an
         * enabled flow or broaden the local publisher's evidence contract.
         * Persist the reason under the same parent/evidence locks, then back
         * off so other pending operations can progress. Disabling publishing
         * is reversible and the ordinary skip path accepts this diagnostic. */
        if (!vr_db_transaction_query(tx,"UPDATE operation_inbox SET last_error=$2,"
            " available_at=now()+interval '1 minute',updated_at=now() WHERE id=$1::uuid RETURNING id",
            2,(const char *[]){id,REMOTE_AUTO_BLOCK},&done,error)) goto out;
        if (vr_db_result_rows(done)!=1) {
            vr_error_set(error,VR_ERROR_CONFLICT,"remote publish block lost the active cursor");goto out;
        }
        changed=true;
        goto commit;
    }
    const char *p[7];
    for (size_t i=0;i<5;i++) p[i]=vr_db_result_value(locked,0,i,NULL);
    p[5]=!strcmp(p[4],"publish")?PUBLISH_SKIP:CLEANUP_SKIP;
    p[6]=vr_db_result_value(locked,0,5,NULL);
    if (!vr_db_transaction_query(tx,complete_sql,7,p,&done,error)) goto out;
    if (vr_db_result_rows(done)!=1) {
        vr_error_set(error,VR_ERROR_CONFLICT,"publish skip lost the active cursor");goto out;
    }
    changed=true;
commit:
    ok=vr_db_transaction_commit(tx,error);tx=NULL;
    *worked=ok&&changed;
out:
    vr_db_result_free(done);vr_db_result_free(locked);vr_db_result_free(first);vr_db_result_free(gate);
    if (tx) vr_db_transaction_rollback(tx);
    return ok;
}
