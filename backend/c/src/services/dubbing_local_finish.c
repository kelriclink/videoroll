#include "dubbing_local.h"

#include <string.h>

/* vr_dub_lock already took task -> workflow -> operation locks before the
 * caller registered the artifact. Read the cursor in that transaction, not
 * from the claim: P1 may have published while the mux was running. */
static bool finish_workflow(vr_db_transaction *tx,const char *const p[],vr_error *error) {
    vr_db_result *row=NULL;
    if (!vr_db_transaction_query(tx,
        "SELECT CASE WHEN jsonb_typeof(configuration->'post_publish_p2')='string' THEN 'post'"
        " WHEN configuration->'parallel_echo'='true'::jsonb OR configuration->'parallel_youdub'='true'::jsonb"
        " THEN CASE WHEN current_stage='dubbing' THEN 'last' ELSE 'independent' END"
        " WHEN current_stage='dubbing' THEN 'publish' END FROM vr2_workflows w"
        " WHERE id=$1::uuid AND task_id=$2::uuid AND generation=$3::int AND state='running'"
        " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n WHERE n.task_id=w.task_id AND n.generation>w.generation)"
        " FOR UPDATE",3,(const char *[]){p[1],p[2],p[4]},&row,error)) return false;
    const char *route=vr_db_result_rows(row)==1?vr_db_result_value(row,0,0,NULL):NULL;
    bool post=route&&!strcmp(route,"post"),last=route&&!strcmp(route,"last");
    bool independent=route&&!strcmp(route,"independent"),publish=route&&!strcmp(route,"publish");
    vr_db_result_free(row);
    if (publish) {
        /* Reuse only the matching pending operation. A conflicting key must
         * never redirect the cursor to an unrelated or spent publication. */
        const char *next[]={p[1],p[2],p[4]};
        if (!vr_db_transaction_query(tx,
            "INSERT INTO operation_inbox(id,workflow_id,task_id,stage,generation,operation_key,"
            " request_json,max_attempts,runtime_engine) VALUES(gen_random_uuid(),$1::uuid,$2::uuid,"
            " 'publish',$3::int,'vr2:'||$1::uuid::text||':publish:'||$3::int::text,'{}'::jsonb,1,'rust-v2')"
            " ON CONFLICT(operation_key) DO NOTHING",3,next,&row,error)) return false;
        vr_db_result_free(row);
        return vr_dub_one(tx,
            "UPDATE vr2_workflows w SET current_stage='publish',updated_at=now() WHERE id=$1::uuid"
            " AND task_id=$2::uuid AND generation=$3::int AND state='running' AND current_stage='dubbing'"
            " AND EXISTS(SELECT 1 FROM operation_inbox j WHERE j.operation_key='vr2:'||w.id::text||':publish:'||w.generation::text"
            " AND j.workflow_id=w.id AND j.task_id=w.task_id AND j.generation=w.generation AND j.stage='publish'"
            " AND j.runtime_engine='rust-v2' AND j.status='pending' AND j.max_attempts=1 FOR UPDATE) RETURNING id",
            3,next,error);
    }
    if (!post&&!last&&!independent) {
        vr_error_set(error,VR_ERROR_CONFLICT,"dubbing workflow no longer active");return false;
    }
    /* Independent P2 never changes P1's cursor, task status or timestamps. */
    if (!independent&&!vr_dub_one(tx,"UPDATE vr2_workflows SET state='succeeded',updated_at=now()"
        " WHERE id=$1::uuid AND state='running' RETURNING id",1,p+1,error)) return false;
    return vr_dub_one(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,$3,'{}'::jsonb) RETURNING id",3,
        (const char *[]){p[1],p[0],post?"workflow.post_publish_dubbing_completed":"workflow.parallel_dubbing_completed"},error);
}

bool vr_dub_local_finish(vr_dubbing *d,vr_db_transaction *tx,const char *receipt,vr_error *error) {
    if (!d||!tx||!receipt||!*receipt) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"missing local dubbing receipt");return false;
    }
    const char *p[]={d->params[0],d->params[1],d->params[2],d->params[3],d->params[4],receipt};
    /* Never wait for the pause writer while holding operation locks. Check
     * paused in the NEXT statement so its READ COMMITTED snapshot is fresh. */
    return vr_dub_one(tx,"SELECT 1 WHERE pg_try_advisory_xact_lock_shared(hashtext('videoroll:v2:job-claim'))",
        0,NULL,error)&&vr_dub_one(tx,
        "WITH completed AS (UPDATE operation_inbox j SET status='succeeded',result_json=$6::jsonb,last_error=NULL,"
        " lease_token=NULL,lease_owner=NULL,lease_until=NULL,finished_at=now(),updated_at=now()"
        " WHERE id=$1::uuid AND workflow_id=$2::uuid AND task_id=$3::uuid AND lease_token=$4::uuid"
        " AND generation=$5::int AND stage='dubbing' AND runtime_engine='rust-v2' AND status='running'"
        " AND lease_until>clock_timestamp() AND external_ticket IS NULL AND " DUB_UNPAUSED
        " AND result_json->'local_render_ready'='true'::jsonb AND dubbing_model_status='succeeded'"
        " AND dubbing_model_job_id::text=$6::jsonb->>'native_id' AND dubbing_output_video_key=$6::jsonb->>'video_key'"
        " AND dubbing_output_video_key=$6::jsonb#>>'{result,storage_key}' AND NOT ($6::jsonb ? 'skipped')"
        " AND EXISTS(SELECT 1 FROM tasks WHERE id=j.task_id AND runtime_owner='rust' AND stopped_status IS NULL"
        " AND status NOT IN ('failed','canceled'))"
        " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=j.task_id AND a.kind='video_dubbed'"
        " AND a.storage_key=j.dubbing_output_video_key AND a.sha256=$6::jsonb#>>'{result,sha256}'"
        " AND a.size_bytes>0 AND to_jsonb(a.size_bytes)=$6::jsonb#>'{result,size_bytes}')"
        " RETURNING id,workflow_id,result_json) INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " SELECT gen_random_uuid(),workflow_id,id,'job.succeeded',jsonb_build_object('stage','dubbing','result',result_json)"
        " FROM completed RETURNING id",6,p,error)&&finish_workflow(tx,p,error);
}
