#include "videoroll/bilibili_native_queue.h"
#include "videoroll/bilibili_worker_wire_bridge.h"
#include "bilibili_native_authority.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "bilibili_auto_youtube.inc"

/* The scheduler's advisory lock serializes claims and respects the existing
 * pause fence. No stale/running row is ever selected for another POST. */
static const char claim_sql[]=
    "WITH candidate AS (SELECT j.id,p.id AS original FROM operation_inbox j"
    " JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id AND w.generation=j.generation"
    " JOIN tasks t ON t.id=j.task_id"
    " JOIN publish_jobs p ON p.id::text=w.configuration#>>'{bilibili_direct_v1,publish_job_id}' AND p.task_id=t.id"
    " JOIN operation_inbox i ON i.operation_key='publish-job:'||p.id::text"
    " WHERE j.runtime_engine='rust-v2' AND j.stage='publish' AND j.status='pending'"
    " AND j.attempt_count=0 AND j.max_attempts=1 AND j.available_at<=now() AND j.lease_token IS NULL"
    " AND j.operation_key='vr2:'||w.id::text||':publish:'||w.generation::text"
    " AND t.runtime_owner='rust' AND t.status='publishing' AND t.stopped_status IS NULL"
    " AND t.source_license::text<>'unknown' AND " VR_BILI_SOURCE_SCOPE
    " AND w.state='running' AND w.current_stage='publish'"
    " AND w.configuration->'auto_publish_platforms'=jsonb_build_array('bilibili'::text)"
    " AND w.configuration#>>'{bilibili_direct_v1,typeid_mode}' IN ('meta','bilibili_predict')"
    " AND NOT (w.configuration ?| ARRAY['bilibili_auto_job_id','post_publish_p2'])"
    " AND NOT COALESCE(w.configuration->'parallel_echo'='true'::jsonb,false)"
    " AND NOT COALESCE(w.configuration->'parallel_youdub'='true'::jsonb,false)"
    " AND p.platform='bilibili' AND " VR_BILI_DIRECT_SCOPE " AND p.state='submitting' AND p.started_at IS NULL"
    " AND p.lease_owner='rust-v2' AND p.lease_until>clock_timestamp()"
    " AND i.runtime_engine='python' AND i.status='processing' AND i.lease_owner='rust-v2' AND i.lease_until>clock_timestamp()"
    " AND NOT EXISTS(SELECT 1 FROM vr2_jobs x WHERE x.stage='publish' AND x.state='running' AND x.lease_until>clock_timestamp())"
    " AND NOT COALESCE((SELECT value_json->'paused'='true'::jsonb FROM app_settings WHERE key='workflow.global_pause'),false)"
    " AND NOT COALESCE((SELECT value_json->'bilibili'='false'::jsonb FROM app_settings WHERE key='publish.platforms'),false)"
    " AND NOT COALESCE((SELECT value_json->'ai_activity_enabled'='true'::jsonb FROM app_settings WHERE key='bilibili.publish'),false)"
    " ORDER BY t.priority DESC,j.available_at,j.created_at,j.id LIMIT 1 FOR UPDATE OF j SKIP LOCKED)"
    " UPDATE operation_inbox j SET status='running',attempt_count=1,lease_token=gen_random_uuid(),"
    " lease_owner='" VR_BILI_NATIVE_OWNER "',lease_until=clock_timestamp()+interval '4 hours 5 minutes',"
    " started_at=now(),heartbeat_at=now(),updated_at=now() FROM candidate c WHERE j.id=c.id"
    " RETURNING j.task_id::text,j.workflow_id::text,j.id::text,j.lease_token::text,j.generation::text";

bool vr_bilibili_native_tick(vr_db_pool *db,const vr_config *cfg,const atomic_bool *cancel,bool *worked,vr_error *e){
    if(!db||!cfg||!cfg->native_bilibili_allowed||!worked)return false;
    *worked=false;
    if(cancel&&atomic_load(cancel))return true;
    vr_db_transaction *tx=NULL;
    vr_db_result *r=NULL;
    bool ok=false;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='5s'",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,"SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&r,e))goto done;
    vr_db_result_free(r);r=NULL;
    if(!vr_db_transaction_query(tx,claim_sql,0,NULL,&r,e))goto done;
    if(!vr_db_result_rows(r)){
        vr_db_transaction_rollback(tx);tx=NULL;
        ok=prepare_auto(db,cfg,cancel,worked,e);goto done;
    }
    const char *field[5];
    for(size_t i=0;i<5;i++)if(!(field[i]=vr_db_result_value(r,0,i,NULL)))goto done;
    errno=0;char *end=NULL;long generation=strtol(field[4],&end,10);
    if(errno||!end||*end||generation<0||generation>INT32_MAX)goto done;
    vr_bili_worker_item item={field[0],field[1],field[2],field[3],(int32_t)generation};
    vr_db_result *event=NULL;
    if(!vr_db_transaction_query(tx,"INSERT INTO workflow_events(id,workflow_id,job_id,kind,details)"
        " VALUES(gen_random_uuid(),$1::uuid,$2::uuid,'job.claimed',jsonb_build_object('stage','publish','executor','c-bilibili-v1'))",
        2,(const char *const[]){item.workflow,item.job},&event,e)){vr_db_result_free(event);goto done;}
    vr_db_result_free(event);
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok)goto done;
    *worked=true;
    vr_bili_worker_bridge_result result=vr_bili_worker_wire_bridge_draft(db,cfg,item.lease_token,&item,NULL,cancel,e);
    ok=result==VR_BILI_BRIDGE_CONFIRMED_SETTLED||result==VR_BILI_BRIDGE_UNKNOWN_SETTLED||result==VR_BILI_BRIDGE_REJECTED_SETTLED;
    /* Claim is never undone or converted back to pending. In particular a
     * crash/commit error after remote execution requires reconciliation. */
done:
    if(tx)vr_db_transaction_rollback(tx);
    vr_db_result_free(r);
    return ok;
}
