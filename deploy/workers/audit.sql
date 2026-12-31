\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='30s';
SET LOCAL lock_timeout='2s';
SET LOCAL search_path=pg_catalog,public;
SELECT current_database(), now(),
 (SELECT value_json->'paused' FROM app_settings WHERE key='workflow.global_pause') AS paused,
 (SELECT value_json->'auto_publish' FROM app_settings WHERE key='subtitle.auto_profile') AS auto_publish,
 (SELECT value_json->>'translate_model_id' FROM app_settings WHERE key='subtitle.auto_profile') AS current_translation,
 (SELECT value_json->>'default_model' FROM app_settings WHERE key='subtitle.asr') AS current_asr;

-- Never infer completion from a lease, or recover other generations implicitly.
WITH review AS (
SELECT j.task_id, j.workflow_id, j.id AS job_id, j.generation, t.status, j.lease_until,
 j.attempts, j.max_attempts, s.status AS mirror, s.heartbeat_at, s.lease_until AS mirror_until,
 s.operation_key=j.operation_key AS same_operation,
 w.configuration->'legacy_auto_runtime_profile' AS legacy,
 s.request_json#>>'{asr,engine}' AS engine, s.request_json#>>'{asr,model}' AS model,
 s.request_json#>>'{translate,provider}' AS provider,
 s.request_json->'resume' AS prior_resume,
 ARRAY(SELECT a.kind FROM assets a WHERE a.task_id=t.id ORDER BY a.kind) AS artifacts,
 (SELECT count(*) FROM subtitles WHERE task_id=t.id) AS tracks,
 (SELECT count(*) FROM ai_usage_events WHERE task_id=t.id) AS usage_events,
 (SELECT count(*) FROM translation_agent_runs WHERE task_id=t.id AND checkpoint IS NOT NULL) AS agent_checkpoints,
 ARRAY(SELECT status FROM translation_agent_runs WHERE task_id=t.id) AS agent_states,
 ARRAY(SELECT state FROM storage_workdirs WHERE task_id=t.id) AS workdirs,
 CASE WHEN w.state='running' AND w.current_stage=j.stage AND w.generation=j.generation
   AND t.runtime_owner='rust' AND t.stopped_status IS NULL AND t.status NOT IN ('published','publishing','canceled')
   AND j.attempts<j.max_attempts AND j.lease_until IS NOT NULL AND j.external_ticket IS NULL
   AND s.status='running' AND s.lease_until<=now() AND s.operation_key=j.operation_key
   AND NOT coalesce(t.lock_until>now(),false)
   AND NOT EXISTS(SELECT FROM vr2_workflows WHERE task_id=t.id AND generation>w.generation)
   AND NOT EXISTS(SELECT FROM subtitle_jobs WHERE task_id=t.id AND lease_until>now())
   AND NOT EXISTS(SELECT FROM translation_agent_runs WHERE task_id=t.id AND (lease_until>now() OR status::text='running'))
   AND NOT EXISTS(SELECT FROM storage_workdirs WHERE task_id=t.id AND (lease_until>now() OR state<>'retained'))
   AND NOT EXISTS(SELECT FROM assets a JOIN storage_objects o USING(storage_key)
                  WHERE a.task_id=t.id AND o.lease_until>now())
   AND s.request_json#>>'{input,key}'=(SELECT storage_key FROM assets WHERE task_id=t.id AND kind='video_raw'
                                        ORDER BY created_at DESC,id DESC LIMIT 1)
   AND s.request_json#>>'{asr,model}'=(SELECT value_json->>'default_model' FROM app_settings WHERE key='subtitle.asr')
   AND s.request_json#>>'{asr,engine}'=(SELECT value_json->>'default_engine' FROM app_settings WHERE key='subtitle.asr')
   AND NOT EXISTS(SELECT FROM ai_usage_events WHERE task_id=t.id)
   AND NOT EXISTS(SELECT FROM translation_agent_runs WHERE task_id=t.id AND checkpoint IS NOT NULL)
   AND NOT EXISTS(SELECT FROM subtitles WHERE task_id=t.id)
   AND NOT EXISTS(SELECT FROM assets WHERE task_id=t.id AND kind='subtitle_srt')
   AND w.configuration='{"legacy_auto_runtime_profile":true}'::jsonb
   THEN 'REVIEW_CHECKPOINTS_AND_RUNTIME' ELSE 'HOLD' END AS disposition
FROM vr2_jobs j JOIN vr2_workflows w ON w.id=j.workflow_id AND w.task_id=j.task_id
JOIN tasks t ON t.id=j.task_id LEFT JOIN subtitle_jobs s ON s.id=j.id AND s.task_id=t.id
WHERE j.stage='subtitle' AND j.state='running' AND (j.lease_until IS NULL OR j.lease_until<=now())
 )
SELECT review.*, CASE WHEN disposition='REVIEW_CHECKPOINTS_AND_RUNTIME' THEN
 format('videoroll-c subtitle-snapshot-tick %s %s', task_id, workflow_id) END AS after_manual_review_only
FROM review ORDER BY task_id;

-- All batches are evidence, not proof that any particular generation was published.
SELECT w.id AS workflow, w.task_id, w.generation, t.status, p.id AS publish_job, p.platform, p.state,
 p.batch_id=t.active_publish_batch_id AS active_batch, p.bili_account_id, p.aid, p.bvid, p.external_id,
 p.upload_active, p.lease_until, p.updated_at,
 ARRAY(SELECT id FROM vr2_jobs WHERE workflow_id=w.id AND stage='dubbing' AND state='pending') AS held_dubs,
 ARRAY(SELECT state FROM vr2_social_publish_intents WHERE task_id=w.task_id) AS social,
 ARRAY(SELECT state FROM vr2_bilibili_p2_appends WHERE task_id=w.task_id) AS p2
FROM vr2_workflows w JOIN tasks t ON t.id=w.task_id LEFT JOIN publish_jobs p ON p.task_id=t.id
WHERE w.current_stage='publish' AND w.state='unknown' ORDER BY w.id,p.updated_at;
COMMIT;
