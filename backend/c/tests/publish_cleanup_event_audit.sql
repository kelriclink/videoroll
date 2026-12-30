-- Fixture query only; run inside a REPEATABLE READ READ ONLY transaction.
-- Parameters: one outbox UUID and the fixture's clock. No payload leaves SQL.
WITH input AS (SELECT $1::uuid AS event_id, $2::timestamptz AS as_of),
envelope AS MATERIALIZED (
  SELECT p.as_of, b.id AS batch_id, t.id AS task_id, b.state AS batch_state,
         t.status::text AS task_status, e.available_at,
    CASE
      WHEN isfinite(p.as_of) IS NOT TRUE THEN 'invalid_fixture_clock'
      WHEN e.id IS NULL THEN 'missing_event'
      WHEN e.task_name <> 'rust.publish.cleanup' OR e.status <> 'native_pending'
        THEN 'not_native_pending_cleanup'
      WHEN (e.event_type = 'publish.cleanup' AND e.aggregate_type = 'publish_batch'
        AND t.id IS NOT NULL AND e.operation_key = 'publish-cleanup:' || b.id::text
        AND e.args_json->'args' = jsonb_build_array(t.id, b.id)
        AND coalesce(e.args_json->'kwargs', '{}'::jsonb) = '{}'::jsonb) IS NOT TRUE
        THEN 'envelope_mismatch'
      WHEN e.attempt_count <> 0 OR e.delivered_at IS NOT NULL OR e.lease_owner IS NOT NULL
        OR e.lease_until IS NOT NULL OR e.heartbeat_at IS NOT NULL THEN 'takeover_fence'
      WHEN NOT isfinite(e.available_at) THEN 'invalid_availability'
      WHEN e.available_at > p.as_of THEN 'event_not_due'
      WHEN EXISTS (SELECT 1 FROM pipeline_runs w WHERE w.task_id = t.id AND w.engine <> 'rust-v2'
        AND w.state NOT IN ('succeeded','failed','canceled','completed','superseded'))
        THEN 'historical_workflow_active'
      WHEN i.id IS NOT NULL THEN CASE WHEN i.runtime_engine = 'rust-publish-batch'
        AND i.status = 'completed' AND isfinite(i.completed_at) THEN 'existing_completed'
        ELSE 'operation_requires_reconciliation' END
      WHEN t.runtime_owner IS DISTINCT FROM 'rust' THEN 'foreign_task_owner'
      WHEN b.cleanup_enqueued_at IS NOT NULL THEN 'already_scheduled'
    END AS early_reason
  FROM input p LEFT JOIN outbox_events e ON e.id = p.event_id
  LEFT JOIN publish_batches b ON b.id = CASE
    WHEN e.aggregate_id COLLATE "C" ~ '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'
    THEN e.aggregate_id::uuid END
  LEFT JOIN tasks t ON t.id = b.task_id
  LEFT JOIN operation_inbox i ON i.operation_key = e.operation_key
),
batches AS MATERIALIZED (
  SELECT b.id, b.state, b.finished_at, b.created_at, b.expected_targets,
         CASE WHEN jsonb_typeof(b.expected_targets) = 'array'
              THEN jsonb_array_length(b.expected_targets) END AS target_count
  FROM envelope e JOIN publish_batches b ON b.task_id = e.task_id WHERE e.early_reason IS NULL
),
targets AS MATERIALIZED (
  SELECT b.id, b.state, b.finished_at, b.created_at,
    CASE WHEN jsonb_typeof(j->'platform') = 'string' THEN j->>'platform' END COLLATE "C" AS platform,
    COALESCE(CASE WHEN jsonb_typeof(j->'account_id') = 'string'
      THEN NULLIF(j->>'account_id', '') END, 'default') COLLATE "C" AS account,
    CASE WHEN jsonb_typeof(j->'key') = 'string' THEN NULLIF(j->>'key', '') END COLLATE "C" AS stated_key
  FROM batches b CROSS JOIN LATERAL jsonb_array_elements(
    CASE WHEN b.target_count BETWEEN 1 AND 64 THEN b.expected_targets ELSE '[]'::jsonb END) AS j
),
invalid_targets AS (
  SELECT 1 FROM batches WHERE target_count IS NULL OR target_count > 64
  UNION ALL
  SELECT 1 FROM targets WHERE platform IS NULL OR platform NOT IN ('bilibili','douyin','xiaohongshu','kuaishou')
    OR (stated_key IS NOT NULL AND stated_key <> platform || ':' || account)
  UNION ALL
  SELECT 1 FROM targets GROUP BY id, platform, account HAVING count(*) > 1
),
current_targets AS (
  SELECT DISTINCT ON (platform, account) id, state, finished_at
  FROM targets ORDER BY platform, account, created_at DESC, id DESC
),
target_checks AS (
  SELECT coalesce(bool_or(c.id = e.batch_id), false) AS is_current,
    coalesce(bool_and(c.state = 'succeeded'), false) AS all_successful,
    bool_or(c.finished_at IS NULL) AS missing_finish,
    bool_or(NOT isfinite(c.finished_at)) AS invalid_finish,
    max(c.finished_at) FILTER (WHERE isfinite(c.finished_at)) + interval '24 hours' AS due
  FROM current_targets c CROSS JOIN envelope e
),
decision AS (
  SELECT e.as_of, e.available_at, c.due, CASE
    WHEN e.early_reason IS NOT NULL THEN e.early_reason
    WHEN EXISTS (SELECT 1 FROM invalid_targets) THEN 'invalid_target_set'
    WHEN NOT c.is_current THEN 'superseded'
    WHEN e.task_status = 'canceled' THEN 'canceled'
    WHEN e.task_status <> 'published' OR e.batch_state <> 'succeeded' OR NOT c.all_successful
      THEN 'targets_not_successful'
    WHEN c.invalid_finish THEN 'invalid_target_finish'
    WHEN c.missing_finish THEN 'target_finish_missing'
    WHEN c.due > e.as_of THEN 'target_retention_window'
    -- Same blockers as Rust storage::publication_cleanup_blocked; substitute the fixed clock.
    WHEN EXISTS (SELECT 1 FROM pipeline_runs WHERE task_id=e.task_id
           AND state IN ('submitted','submitting','running','paused','unknown','cancel_requested'))
      OR EXISTS (SELECT 1 FROM operation_inbox WHERE task_id=e.task_id
           AND status IN ('pending','queued','awaiting','running','processing','dispatching','accepted','unknown'))
      OR EXISTS (SELECT 1 FROM publish_jobs WHERE task_id=e.task_id AND
           (state::text IN ('draft','submitting','unknown') OR
            (state::text='submitted' AND response_json->>'runtime'='rust' AND response_json->>'receipt_verified'='false'
             AND NULLIF(external_id,'') IS NULL AND NULLIF(external_url,'') IS NULL)))
      OR EXISTS (SELECT 1 FROM subtitle_jobs WHERE task_id=e.task_id AND status::text IN ('queued','running'))
      OR EXISTS (SELECT 1 FROM render_jobs WHERE task_id=e.task_id AND status::text IN ('queued','running'))
      OR EXISTS (SELECT 1 FROM render_executions WHERE task_id=e.task_id AND runtime_engine='rust-v2'
           AND (state IN ('queued','running','uploading','paused','unknown') OR lease_until>e.as_of))
      OR EXISTS (SELECT 1 FROM dubbing_jobs WHERE task_id=e.task_id
           AND (status IN ('queued','preparing','synthesizing','aligning','mixing','rendering','pause_requested','cancel_requested')
             OR (status IN ('paused','preview_ready','needs_review') AND updated_at>e.as_of-interval '7 days')))
      OR EXISTS (SELECT 1 FROM vr2_workflows w WHERE w.task_id=e.task_id
           AND w.generation=(SELECT MAX(generation) FROM vr2_workflows WHERE task_id=e.task_id)
           AND w.state<>'canceled' AND jsonb_typeof(w.configuration->'post_publish_p2')='string'
           AND NOT EXISTS (SELECT 1 FROM vr2_bilibili_p2_appends p
             WHERE p.publish_job_id::text=w.configuration->>'post_publish_p2' AND p.state='published'))
      OR EXISTS (SELECT 1 FROM vr2_bilibili_p2_appends WHERE task_id=e.task_id AND state<>'published')
      OR EXISTS (SELECT 1 FROM vr2_social_publish_intents WHERE task_id=e.task_id AND state NOT IN ('submitted','published','failed'))
      THEN 'active_or_unresolved_media_work'
    ELSE 'event_preconditions_met'
  END AS reason FROM envelope e CROSS JOIN target_checks c
)
SELECT jsonb_build_object(
  'decision', CASE
    WHEN reason IN ('missing_event','not_native_pending_cleanup') THEN 'ignore'
    WHEN reason IN ('existing_completed','already_scheduled','superseded','canceled') THEN 'would_ack'
    WHEN reason IN ('event_not_due','targets_not_successful','target_finish_missing',
                    'target_retention_window','active_or_unresolved_media_work') THEN 'wait'
    WHEN reason = 'event_preconditions_met' THEN 'review_storage'
    ELSE 'held' END,
  'reason', reason,
  'next_recheck_at', CASE
    WHEN reason = 'event_not_due' THEN available_at
    WHEN reason = 'target_retention_window' THEN due
    WHEN reason IN ('targets_not_successful','target_finish_missing','active_or_unresolved_media_work')
      THEN as_of + interval '10 minutes'
    WHEN reason IN ('historical_workflow_active','operation_requires_reconciliation','foreign_task_owner')
      THEN as_of + interval '30 minutes' END,
  'read_only', true, 'deletion_authorized', false,
  'storage_analysis', 'not_evaluated'
) FROM decision;
