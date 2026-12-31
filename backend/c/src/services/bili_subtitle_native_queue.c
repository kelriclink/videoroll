#include "videoroll/bilibili_native_queue.h"
#include "videoroll/bili_subtitle_wire_adapter_draft.h"
#include <string.h>

typedef struct {
    vr_db_pool *db;
    const char *stage,*lease;
} actor;

static bool exclusive(void *context,const vr_bili_subtitle_claim_view *view,const char *lease,
    const atomic_bool *cancel,vr_error *e){
    actor *a=context;vr_db_result *r=NULL;
    bool ok=(!cancel||!atomic_load(cancel))&&!strcmp(view->publish_stage,a->stage)&&!strcmp(a->lease,lease)&&
        vr_db_query_params(a->db,"SELECT 1 FROM vr2_bilibili_subtitle_syncs WHERE publish_job_id=$1::uuid"
            " AND lease_token=$2::uuid AND state IN ('running','submitting') AND lease_until>clock_timestamp()",
            2,(const char *const[]){a->stage,a->lease},&r,e)&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);return ok;
}

/* A lost submitting lease is quarantined, never taken for a new preSave.
 * Running means preparation only; individual previous ACKs stay in submitted. */
static const char recover_sql[]=
    "WITH expired AS (UPDATE vr2_bilibili_subtitle_syncs s SET state=CASE WHEN state='submitting' THEN 'unknown'"
    " WHEN attempts>=8 THEN 'failed' ELSE 'retry' END,lease_token=NULL,lease_until=NULL,"
    " next_attempt_at=now()+interval '60 seconds',updated_at=now(),"
    " last_error=CASE WHEN state='submitting' THEN 'subtitle preSave expired; verify before retry'"
    " WHEN attempts>=8 THEN 'subtitle preparation expired; attempt budget exhausted' ELSE 'subtitle preparation expired' END"
    " WHERE ((state IN ('running','submitting') AND lease_until<now()) OR (state='retry' AND attempts>=8))"
    " AND EXISTS(SELECT 1 FROM vr2_workflows w WHERE w.id=s.workflow_id AND w.configuration ? 'bilibili_direct_v1')"
    " RETURNING publish_job_id,state) DELETE FROM storage_object_refs r USING expired"
    " WHERE expired.state='failed' AND r.owner_id=expired.publish_job_id"
    " AND r.owner_type='bilibili_subtitle' AND r.role='native_srt'";
/* Recover across a crash between confirmed P2 and the next subtitle tick.
 * Keep P1 ACKs and reacquire both live pins before exposing the new track. */
static const char reopen_sql[]=
    "WITH ready AS (SELECT j.id,s.storage_key src,t.storage_key timeline FROM operation_inbox j"
    " JOIN vr2_workflows w ON w.id=j.workflow_id AND w.configuration ? 'bilibili_direct_v1'"
    " JOIN vr2_dubbing_runs d ON d.job_id=j.p2_dubbing_job_id AND d.task_id=j.task_id AND d.source_srt_key=j.bili_sync_source_key"
    " JOIN storage_objects s ON s.storage_key=j.bili_sync_source_key AND s.state='live'"
    " JOIN storage_objects t ON t.storage_key=regexp_replace(s.storage_key,'/subtitle[.]srt$','/segments.json') AND t.state='live'"
    " WHERE j.runtime_engine='rust-v2' AND j.stage='publish' AND j.status='succeeded' AND j.p2_state='published'"
    " AND j.bili_sync_parts=1 AND j.bili_sync_state IN ('submitted','pending','retry') AND s.storage_key<>t.storage_key"
    " AND j.result_json @> '{\"native_bilibili\":true,\"confirmed\":true,\"parts\":1}'::jsonb"
    " AND EXISTS(SELECT 1 FROM assets a WHERE a.task_id=j.task_id AND a.kind='segments_json' AND a.storage_key=t.storage_key)"
    " ORDER BY j.id LIMIT 1 FOR UPDATE OF s,t,j SKIP LOCKED),"
    " reopened AS (UPDATE operation_inbox j SET bili_sync_parts=2,bili_sync_attempts=0,bili_sync_next_attempt_at=now(),"
    " bili_sync_state='pending',bili_sync_reference_deadline=now()+interval '7 days',updated_at=now()"
    " FROM ready r WHERE j.id=r.id RETURNING j.id,r.src,r.timeline)"
    " INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role)"
    " SELECT unnest(ARRAY[src,timeline]),'bilibili_subtitle',id,'native_srt' FROM reopened ON CONFLICT DO NOTHING";
static const char claim_sql[]=
    "WITH candidate AS (SELECT s.publish_job_id FROM vr2_bilibili_subtitle_syncs s"
    " JOIN vr2_jobs j ON j.id=s.publish_job_id JOIN vr2_workflows w ON w.id=s.workflow_id AND j.workflow_id=w.id"
    " WHERE s.state IN ('pending','retry') AND s.next_attempt_at<=now() AND s.attempts<8"
    " AND j.state='succeeded' AND j.stage='publish' AND j.result @> '{\"native_bilibili\":true,\"confirmed\":true}'::jsonb"
    " AND w.configuration ? 'bilibili_direct_v1' AND j.result#>>'{publication_binding,credential_sha256}' ~ '^[a-f0-9]{64}$'"
    " AND NOT EXISTS(SELECT 1 FROM vr2_bilibili_p2_appends a WHERE a.publish_job_id=s.publish_job_id"
    " AND (a.state IN ('queued','uploading','uploaded','submitting') OR (a.state='published' AND s.expected_parts=1)))"
    " AND NOT EXISTS(SELECT 1 FROM app_settings WHERE (key='workflow.global_pause' AND value_json->'paused'='true'::jsonb)"
    " OR (key='bilibili.publish' AND value_json->'subtitle_sync_enabled'='false'::jsonb)"
    " OR (key='bilibili.subtitle_sync.'||j.id::text AND value_json->'enabled'='false'::jsonb)"
    " OR (key='publish.platforms' AND value_json->'bilibili'='false'::jsonb))"
    " ORDER BY s.next_attempt_at,s.publish_job_id LIMIT 1 FOR UPDATE OF s SKIP LOCKED)"
    " UPDATE vr2_bilibili_subtitle_syncs s SET state='running',attempts=attempts+1,lease_token=gen_random_uuid(),"
    " lease_until=clock_timestamp()+interval '5 minutes',updated_at=now() FROM candidate c WHERE s.publish_job_id=c.publish_job_id"
    " RETURNING s.publish_job_id::text,s.lease_token::text,s.expected_parts::text";

static bool finish(actor *a,bool success,vr_error *e){
    vr_db_result *r=NULL;
    const char *args[]={a->stage,a->lease,success?"true":"false"};
    bool ok=vr_db_query_params(a->db,"WITH done AS (UPDATE vr2_bilibili_subtitle_syncs SET state=CASE WHEN $3::boolean THEN 'submitted'"
        " WHEN attempts>=8 THEN 'failed' ELSE 'retry' END,lease_token=NULL,lease_until=NULL,updated_at=now(),"
        " last_error=CASE WHEN $3::boolean THEN NULL ELSE 'Bilibili subtitle source or creator view unavailable' END,"
        " next_attempt_at=now()+least(1800,60*(1<<least(5,greatest(0,attempts-1))))*interval '1 second'"
        " WHERE publish_job_id=$1::uuid AND lease_token=$2::uuid AND state='running' AND lease_until>clock_timestamp()"
        " AND (NOT $3::boolean OR submitted<>'{}'::jsonb) RETURNING publish_job_id,state),"
        " released AS (DELETE FROM storage_object_refs r USING done WHERE r.owner_type='bilibili_subtitle' AND r.role='native_srt'"
        " AND r.owner_id=done.publish_job_id AND done.state IN ('submitted','failed')) SELECT 1 FROM done",
        3,args,&r,e)&&vr_db_result_rows(r)==1U;
    vr_db_result_free(r);return ok;
}

bool vr_bili_subtitle_native_tick(vr_db_pool *db,const vr_config *cfg,const atomic_bool *cancel,bool *worked,vr_error *e){
    if(!db||!cfg||!worked||!cfg->native_bilibili_allowed||!cfg->native_bilibili_subtitles)return false;
    *worked=false;
    if(cancel&&atomic_load(cancel))return true;
    bool ok=false;vr_db_transaction *tx=NULL;vr_db_result *r=NULL;
    if(!vr_db_transaction_begin(db,&tx,e))goto done;
    const char *sql[]={"SET LOCAL statement_timeout='5s'","SELECT pg_advisory_xact_lock(hashtext('videoroll:v2:job-claim'))",recover_sql,reopen_sql,claim_sql};
    for(size_t i=0;i<sizeof(sql)/sizeof(*sql);i++){
        vr_db_result_free(r);r=NULL;
        if(!vr_db_transaction_query(tx,sql[i],0,NULL,&r,e))goto done;
    }
    ok=vr_db_transaction_commit(tx,e);tx=NULL;
    if(!ok||!vr_db_result_rows(r))goto done;
    *worked=true;
    actor a={db,vr_db_result_value(r,0,0,NULL),vr_db_result_value(r,0,1,NULL)};
    const char *parts=vr_db_result_value(r,0,2,NULL);
    if(!a.stage||!a.lease||!parts||(strcmp(parts,"1")&&strcmp(parts,"2"))){ok=false;goto done;}
    unsigned count=!strcmp(parts,"2")?3U:2U;
    for(unsigned i=0;i<count;i++){
        vr_bili_subtitle_wire_adapter *adapter=NULL;vr_bili_subtitle_track_operator op={0};
        vr_bili_subtitle_track_result result=VR_BILI_TRACK_HELD;
        if(vr_bili_subtitle_wire_adapter_new(db,cfg,a.lease,a.lease,i/2U,i==1U?"en":"zh",exclusive,&a,&adapter,e)&&
           vr_bili_subtitle_wire_adapter_bind(adapter,&op,e))
            result=vr_bili_subtitle_run_track_draft(db,cfg,a.lease,a.stage,a.lease,&op,cancel,e);
        vr_bili_subtitle_wire_adapter_free(adapter);
        if(result==VR_BILI_TRACK_ALREADY||result==VR_BILI_TRACK_ACKED)continue;
        if(result==VR_BILI_TRACK_HELD)ok=finish(&a,false,e);
        else ok=result!=VR_BILI_TRACK_UNKNOWN_RETAINED;
        goto done;
    }
    ok=finish(&a,true,e);
done:
    if(tx)vr_db_transaction_rollback(tx);
    vr_db_result_free(r);return ok;
}
