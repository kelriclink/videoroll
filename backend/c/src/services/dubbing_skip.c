#include "dubbing_skip.h"
#include "render_skip_sql.h"
#include <string.h>

/* Only an untouched ordinary operation is eligible. A retry, manual request,
 * remote ticket or a previous P2 must be handled by its original owner. */
static const char candidate_prefix[]=
    "SELECT j.id,w.id,t.id,j.generation,policy.reason FROM tasks t"
    " JOIN vr2_workflows w ON w.task_id=t.id JOIN operation_inbox j ON j.workflow_id=w.id"
    " AND j.task_id=t.id AND j.generation=w.generation AND j.runtime_engine='rust-v2'"
    " JOIN vr2_jobs r ON r.workflow_id=w.id AND r.task_id=t.id AND r.generation=w.generation"
    " AND r.stage='render' AND r.state='succeeded'"
    " CROSS JOIN LATERAL (SELECT CASE WHEN NOT COALESCE("
    " CASE WHEN jsonb_typeof(w.configuration#>'{dubbing,enabled}')='boolean' THEN w.configuration#>'{dubbing,enabled}'='true'::jsonb END,"
    " CASE WHEN jsonb_typeof(w.configuration->'auto_dub_p2')='boolean' THEN w.configuration->'auto_dub_p2'='true'::jsonb END,"
    " (SELECT value_json->'auto_dub_p2'='true'::jsonb FROM app_settings WHERE key='subtitle.auto_profile'),false)"
    " THEN 'automatic P2 dubbing is disabled' WHEN EXISTS(SELECT 1 FROM vr2_jobs s WHERE s.workflow_id=w.id"
    " AND s.task_id=t.id AND s.generation=w.generation AND s.stage='subtitle' AND s.state='succeeded'"
    " AND s.result->'no_speech'='true'::jsonb FOR SHARE SKIP LOCKED)"
    " THEN 'no credible speech: P2 was not generated' END reason) policy"
    " WHERE ($1::uuid IS NULL OR t.id=$1::uuid) AND ($2::uuid IS NULL OR w.id=$2::uuid)"
    " AND ($3::uuid IS NULL OR j.id=$3::uuid) AND policy.reason IS NOT NULL"
    " AND t.runtime_owner='rust' AND t.stopped_status IS NULL AND t.status='rendered'"
    " AND w.state='running' AND w.current_stage='dubbing'"
    " AND COALESCE(w.configuration->'parallel_youdub','false')='false'::jsonb"
    " AND COALESCE(w.configuration->'parallel_echo','false')='false'::jsonb"
    " AND NOT (w.configuration ?| ARRAY['manual_dub_request','manual_dub_operation_key','post_publish_p2',"
    " 'post_publish_auto_append','auto_publish_dubbing_job_id','p1_first','after_render_input','after_render_publish',"
    " 'source_recovery','subtitle_resume_plan','selective_retranslate','historical_adoption','manual_download_only',"
    " 'manual_download_enqueued','bilibili_direct_v1'])"
    " AND j.stage='dubbing' AND j.status='pending' AND j.available_at<=now() AND j.attempt_count=0 AND j.max_attempts>0"
    " AND j.operation_key='vr2:'||w.id::text||':dubbing:'||j.generation::text AND j.external_ticket IS NULL"
    " AND j.lease_token IS NULL AND j.lease_owner IS NULL AND j.lease_until IS NULL AND j.started_at IS NULL"
    " AND j.finished_at IS NULL AND j.last_error IS NULL AND j.request_json='{}' AND COALESCE(j.result_json,'{}')='{}'"
    " AND j.dubbing_model_status IS NULL AND j.dubbing_model_job_id IS NULL AND j.dubbing_output_video_key IS NULL"
    " AND j.dubbing_source_video_key IS NULL AND j.dubbing_source_srt_key IS NULL AND j.dubbing_run_created_at IS NULL"
    " AND j.restart_token IS NULL AND j.recovery_count=0 AND j.completed_at IS NULL AND j.heartbeat_at IS NULL"
    " AND NOT EXISTS(SELECT 1 FROM workflow_events e WHERE e.workflow_id=w.id AND e.job_id=j.id"
    " AND e.kind IN ('job.claimed','job.succeeded','job.awaiting','job.failed_attempt','job.local_render_ready'))"
    " AND NOT EXISTS(SELECT 1 FROM operation_inbox p WHERE p.operation_key='vr2:'||w.id::text||':publish:'||j.generation::text)"
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)"
    " AND NOT EXISTS(SELECT 1 FROM operation_inbox p WHERE p.task_id=t.id AND p.stage IN ('dubbing','publish') AND p.id<>j.id)"
    " AND NOT EXISTS(SELECT 1 FROM assets WHERE task_id=t.id AND kind IN ('video_dubbed','dubbing_audio'))"
    " AND NOT EXISTS(SELECT 1 FROM dubbing_jobs WHERE task_id=t.id)"
    " AND NOT EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=t.id)"
    " AND NOT EXISTS(SELECT 1 FROM publish_batches WHERE task_id=t.id)"
    " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause' AND value_json->'paused'='true'::jsonb)";
static const char candidate_tail[]=
    VR_SKIP_RENDER_EVIDENCE(" FOR SHARE OF x,a,o,b SKIP LOCKED")
    " ORDER BY t.priority DESC,j.available_at,j.id LIMIT 1 FOR UPDATE OF t,w,j,r SKIP LOCKED";

/* No external work is performed, so claim and success share one transaction.
 * Never adopt an existing publish operation; any collision rolls back both
 * events and the cursor along with the skipped receipt. */
static const char complete_sql[]=
    "WITH done AS (UPDATE vr2_jobs SET state='succeeded',attempts=attempts+1,started_at=now(),finished_at=now(),"
    " updated_at=now(),result=jsonb_build_object('skipped',$5::text) WHERE id=$1::uuid AND workflow_id=$2::uuid"
    " AND task_id=$3::uuid AND generation=$4::int AND stage='dubbing' AND state='pending' AND attempts=0"
    " RETURNING id,workflow_id,task_id,generation,result,attempts),"
    " claimed AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
    " SELECT gen_random_uuid(),workflow_id,id,'job.claimed',jsonb_build_object('stage','dubbing','attempts',attempts,"
    " 'previous_state','pending','previous_lease_until',NULL,'lease_token',gen_random_uuid(),'host',NULL,'boot_id',NULL) FROM done),"
    " succeeded AS (INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
    " SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage','dubbing','result',result) FROM done),"
    " next AS (INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,request_json,max_attempts,runtime_engine)"
    " SELECT gen_random_uuid(),workflow_id,task_id,'publish',generation,'vr2:'||workflow_id::text||':publish:'||generation::text,"
    " '{}'::jsonb,1,'rust-v2' FROM done RETURNING workflow_id,task_id,generation)"
    " UPDATE vr2_workflows w SET current_stage='publish',updated_at=now() FROM next n WHERE w.id=n.workflow_id"
    " AND w.task_id=n.task_id AND w.generation=n.generation AND w.state='running' AND w.current_stage='dubbing' RETURNING w.id";

bool vr_dubbing_skip_tick(vr_db_pool *db,const char *task,const char *workflow,
                          bool *worked,vr_error *error) {
    vr_db_transaction *tx=NULL;
    vr_db_result *gate=NULL,*first=NULL,*locked=NULL,*done=NULL;
    char candidate_sql[sizeof(candidate_prefix)+sizeof(candidate_tail)-1];
    memcpy(candidate_sql,candidate_prefix,sizeof(candidate_prefix)-1);
    memcpy(candidate_sql+sizeof(candidate_prefix)-1,candidate_tail,sizeof(candidate_tail));
    bool ok=false,completed=false;
    if (worked) *worked=false;
    if (!db||!worked||!error||((task==NULL)!=(workflow==NULL))||(task&&(!*task||!*workflow))) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"expected both task and workflow or neither");return false;
    }
    if (!vr_db_transaction_begin(db,&tx,error)||
        !vr_db_transaction_query(tx,"SELECT 1 WHERE pg_try_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",
                                 0,NULL,&gate,error)) goto out;
    if (!vr_db_result_rows(gate)) goto commit;
    if (!vr_db_transaction_query(tx,candidate_sql,3,(const char *[]){task,workflow,NULL},&first,error)) goto out;
    if (!vr_db_result_rows(first)) goto commit;
    /* Re-read evidence after acquiring all row locks in a fresh snapshot. */
    const char *id=vr_db_result_value(first,0,0,NULL);
    if (!vr_db_transaction_query(tx,candidate_sql,3,(const char *[]){task,workflow,id},&locked,error)) goto out;
    if (!vr_db_result_rows(locked)) goto commit;
    const char *params[5];
    for (size_t i=0;i<5;i++) params[i]=vr_db_result_value(locked,0,i,NULL);
    if (!vr_db_transaction_query(tx,complete_sql,5,params,&done,error)) goto out;
    if (vr_db_result_rows(done)!=1) {
        vr_error_set(error,VR_ERROR_CONFLICT,"dubbing skip lost the active cursor");goto out;
    }
    completed=true;
commit:
    ok=vr_db_transaction_commit(tx,error);tx=NULL;
    *worked=ok&&completed;
out:
    vr_db_result_free(done);vr_db_result_free(locked);vr_db_result_free(first);vr_db_result_free(gate);
    if (tx) vr_db_transaction_rollback(tx);
    return ok;
}
