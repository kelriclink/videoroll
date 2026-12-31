/* An ordinary YouTube flow already owns its publish operation. Build the same
 * typed candidate as a task-action, but bind it to that existing operation.
 * Nothing outside this file can supply a workflow id or an approval via HTTP. */
#include "bilibili_direct_private.h"

static const char auto_sql[]=
    "WITH candidate AS (SELECT j.id,j.workflow_id,t.id task,t.source_url url,t.source_license::text license,"
    " w.configuration c,profile.v opts,t.publish_meta_json meta,d.status dub,d.result_json->>'skipped' skipped,"
    " (SELECT output_video_key FROM vr2_dubbing_runs WHERE job_id=d.id AND task_id=t.id AND model_status='succeeded') p2,"
    " (SELECT storage_key FROM assets WHERE task_id=t.id AND kind='video_final' ORDER BY created_at DESC,id DESC LIMIT 1) p1,"
    " (SELECT storage_key FROM assets WHERE task_id=t.id AND kind='cover_image' ORDER BY created_at DESC,id DESC LIMIT 1) cover,"
    " EXISTS(SELECT 1 FROM publish_jobs WHERE task_id=t.id) OR EXISTS(SELECT 1 FROM publish_batches WHERE task_id=t.id)"
    " OR t.active_publish_batch_id IS NOT NULL OR EXISTS(SELECT 1 FROM vr2_social_publish_intents WHERE task_id=t.id) history"
    " FROM operation_inbox j JOIN tasks t ON t.id=j.task_id JOIN vr2_workflows w ON w.id=j.workflow_id"
    " AND w.task_id=t.id AND w.generation=j.generation JOIN operation_inbox d ON d.workflow_id=w.id"
    " AND d.generation=j.generation AND d.task_id=t.id AND d.runtime_engine='rust-v2' AND d.stage='dubbing'"
    " AND d.status IN ('succeeded','failed') AND d.external_ticket IS NULL"
    " CROSS JOIN LATERAL (SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.auto_profile'),'{}') v) profile"
    " WHERE ($1::uuid IS NULL OR j.id=$1::uuid) AND j.runtime_engine='rust-v2' AND j.stage='publish' AND j.status='pending'"
    " AND j.operation_key='vr2:'||w.id::text||':publish:'||w.generation::text AND j.attempt_count=0 AND j.max_attempts=1"
    " AND j.lease_token IS NULL AND j.lease_owner IS NULL AND j.lease_until IS NULL AND j.external_ticket IS NULL"
    " AND j.started_at IS NULL AND j.finished_at IS NULL AND j.completed_at IS NULL AND j.heartbeat_at IS NULL"
    " AND j.restart_token IS NULL AND j.recovery_count=0 AND j.request_json='{}' AND COALESCE(j.result_json,'{}')='{}'"
    " AND j.available_at<=now() AND (j.last_error IS NULL OR starts_with(j.last_error,'auto_publish_blocked:'))"
    " AND t.runtime_owner='rust' AND t.source_type='youtube' AND t.runtime_origin='youtube_auto' AND t.origin_kind='auto_youtube'"
    " AND t.stopped_status IS NULL AND t.status='rendered' AND w.state='running' AND w.current_stage='publish'"
    " AND w.configuration->'legacy_auto_runtime_profile'='true'::jsonb AND NOT w.configuration ? 'bilibili_direct_v1'"
    " AND COALESCE(w.configuration->'auto_publish',profile.v->'auto_publish')='true'::jsonb"
    " AND NOT EXISTS(SELECT 1 FROM vr2_workflows n WHERE n.task_id=t.id AND n.generation>w.generation)"
    " AND EXISTS(SELECT 1 FROM vr2_jobs r WHERE r.workflow_id=w.id AND r.stage='render' AND r.state='succeeded'"
    " AND r.task_id=t.id AND r.generation=w.generation AND r.external_ticket IS NULL)"
    " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE key='workflow.global_pause' AND value_json->'paused'='true')"
    " ORDER BY t.priority DESC,j.available_at,j.id LIMIT 1 FOR UPDATE OF j,w,t,d SKIP LOCKED),"
    " inputs AS (SELECT a.*,COALESCE(NULLIF(trim(meta->>'title'),''),NULLIF(trim(y.title),'')) title,"
    " COALESCE(meta->>'desc',y.description,'') description,COALESCE(opts->>'publish_title_prefix','') prefix,"
    " COALESCE(opts->>'publish_typeid_mode','bilibili_predict') mode FROM candidate a LEFT JOIN youtube_video_meta y"
    " ON y.task_id=a.task AND a.url='https://www.youtube.com/watch?v='||y.source_id),"
    " plan AS (SELECT *,left(CASE WHEN starts_with(title,prefix) THEN title ELSE prefix||title END,80) headline,"
    " jsonb_build_object('type','storage','key',p1) video,CASE"
    " WHEN c->'youtube_auto_policy_v1' IS DISTINCT FROM 'true'::jsonb THEN 'policy'"
    " WHEN license NOT IN ('authorized','cc','own') OR url IS NULL OR url !~ '^https://www.youtube.com/watch[?]v=[A-Za-z0-9_-]{11}$' THEN 'license'"
    " WHEN history OR (c-ARRAY['legacy_auto_runtime_profile','youtube_auto_policy_v1','auto_publish','auto_publish_platforms',"
    " 'auto_dub_p2','parallel_youdub','dubbing','subtitle','render'])<>'{}'::jsonb THEN 'history'"
    " WHEN COALESCE(c->'auto_publish_platforms',opts->'auto_publish_platforms') IS DISTINCT FROM jsonb_build_array('bilibili'::text)"
    " OR EXISTS(SELECT 1 FROM app_settings WHERE (key='publish.platforms' AND value_json->'bilibili'='false')"
    " OR (key='bilibili.publish' AND value_json->'ai_activity_enabled'='true')) THEN 'platform'"
    " WHEN dub<>'succeeded' OR (p2 IS NULL AND COALESCE(skipped,'') NOT IN ('automatic P2 dubbing is disabled',"
    " 'no credible speech: P2 was not generated')) OR (p2 IS NOT NULL AND skipped IS NOT NULL) THEN 'dubbing'"
    " WHEN p1 IS NULL THEN 'media' WHEN title IS NULL OR mode NOT IN ('meta','bilibili_predict','ai_summary') THEN 'metadata'"
    " END reason FROM inputs) SELECT id,workflow_id,reason,jsonb_build_object('task_id',task,'video',video,"
    " 'video_parts',CASE WHEN p2 IS NULL THEN '[]'::jsonb ELSE jsonb_build_array(jsonb_build_object('video',video,'title',headline),"
    " jsonb_build_object('video',jsonb_build_object('type','storage','key',p2),'title',left(COALESCE(opts->>'auto_dub_p2_prefix','【中配】')||title,80))) END,"
    " 'cover',CASE WHEN cover IS NOT NULL AND opts->'publish_use_youtube_cover'='true' THEN jsonb_build_object('type','storage','key',cover) END,"
    " 'typeid_mode',CASE WHEN mode='meta' OR (mode='ai_summary' AND meta ? 'typeid') THEN 'meta' ELSE 'bilibili_predict' END,"
    " 'meta',jsonb_build_object('title',headline,'desc',url||chr(10)||left(description,900),'source',url,'copyright',2,"
    " 'tags',COALESCE(meta->'tags',jsonb_build_array('YouTube'::text)),'typeid',COALESCE(meta->'typeid','171'::jsonb))) FROM plan";

/* A blocked candidate has no publish lease, receipt or remote effect. Delay
 * reevaluation so unavailable credentials never starve other tasks. */
static bool block_auto(vr_db_pool *db,const char *job,const char *reason,vr_error *e){
    vr_db_result *r=NULL;vr_error_clear(e);
    bool ok=vr_db_query_params(db,"UPDATE operation_inbox j SET last_error='auto_publish_blocked:'||$2::text,"
        " available_at=now()+interval '1 minute',updated_at=now() FROM vr2_workflows w WHERE j.id=$1::uuid"
        " AND j.status='pending' AND j.attempt_count=0 AND w.id=j.workflow_id AND w.current_stage='publish'"
        " AND NOT w.configuration ? 'bilibili_direct_v1' AND j.available_at<=now()",
        2,(const char *[]){job,reason},&r,e);
    vr_db_result_free(r);return ok;
}

static bool prepare_auto(vr_db_pool *db,const vr_config *cfg,const atomic_bool *cancel,bool *worked,vr_error *e){
    vr_db_result *r=NULL,*check=NULL;vr_db_transaction *tx=NULL;vr_bili_direct_candidate c={0};
    vr_bili_prepared_publish prepared={0};char *parts=NULL;yyjson_doc *plan=NULL;
    bool ok=false;const char *reason=NULL,*job=NULL;
    if(!vr_db_transaction_begin(db,&tx,e)||
       !vr_db_transaction_query(tx,auto_sql,1,(const char *[]){NULL},&r,e))goto out;
    vr_db_transaction_rollback(tx);tx=NULL;
    if(!vr_db_result_rows(r)){ok=true;goto out;}
    job=vr_db_result_value(r,0,0,NULL);
    const char *flow=vr_db_result_value(r,0,1,NULL),*body=vr_db_result_value(r,0,3,NULL);
    reason=vr_db_result_value(r,0,2,NULL);
    if(reason)goto out;
    if(!body||strlen(body)>VR_BILI_DIRECT_BODY_MAX){reason="metadata";goto out;}
    const char *phase=NULL;
    int status=vr_bili_direct_prepare_auto(db,cfg,body,strlen(body),cancel,&c,&phase,e);
    if(status!=200){if(status!=500&&status!=503)reason=phase;goto out;}
    plan=yyjson_read(c.media_plan_json,strlen(c.media_plan_json),0);
    if(!plan||!vr_bili_direct_project(&c,cfg,plan,&prepared,&parts)){reason="media";goto out;}
    if(vr_publish_review_ensure_approved_v1(db,cfg->storage_root,c.task_id,c.archive_meta_json,cancel,e)!=200){reason="review";goto out;}
    /* No database transaction spans credential or review work. Re-read the
     * complete typed request under task, workflow and physical stage locks. */
    if(!vr_db_transaction_begin(db,&tx,e)||!vr_db_transaction_query(tx,
        "SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",0,NULL,&check,e))goto out;
    vr_db_result_free(check);check=NULL;
    if(!vr_db_transaction_query(tx,auto_sql,1,&job,&check,e))goto out;
    if(!vr_db_result_rows(check)||vr_db_result_value(check,0,2,NULL)||strcmp(flow,vr_db_result_value(check,0,1,NULL))||
       strcmp(body,vr_db_result_value(check,0,3,NULL))){ok=true;goto out;}
    vr_db_result_free(check);check=NULL;
    if(!vr_db_transaction_query(tx,"UPDATE operation_inbox SET last_error=NULL WHERE id=$1::uuid",1,&job,&check,e))goto out;
    status=vr_bili_youtube_bind_tx(tx,&prepared,flow,cancel,e);
    if(status!=200){if(status!=500)reason="media";goto out;}
    ok=vr_db_transaction_commit(tx,e);tx=NULL;*worked=ok;
out:
    if(tx)vr_db_transaction_rollback(tx);
    if(reason&&!(cancel&&atomic_load(cancel)))ok=block_auto(db,job,reason,e);
    vr_db_result_free(check);vr_db_result_free(r);free(parts);yyjson_doc_free(plan);vr_bili_direct_candidate_clear(&c);
    return ok;
}
